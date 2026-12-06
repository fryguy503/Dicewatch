#include "incoming_protocol.hpp"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <system_error>
#include <utility>

namespace dicewatch {
namespace {

constexpr std::size_t max_channel_name_bytes = 63;
constexpr std::size_t max_channel_body_bytes = 0x7ff;
constexpr std::size_t channel_header_bytes = 21;
constexpr std::size_t channel_trailer_bytes = 15;
constexpr std::string_view opening_prefix = "Loot roll open for ";
constexpr std::string_view command_separator = ". Use /random ";
constexpr std::string_view control_prefix = "Dicewatch [DW1 ";
constexpr std::string_view opening_marker = " [DW1 ";
constexpr std::string_view numbered_round_prefix = "Dicewatch round ";
constexpr std::string_view timer_prefix = " now ends in ";
constexpr std::string_view no_timer = " now has no time limit.";
constexpr std::string_view close_prefix = " is closed. ";
constexpr std::string_view no_eligible_rolls = "No eligible rolls.";
constexpr std::string_view winner_prefix = "Roll winner ";
constexpr std::string_view tie_prefix = "Roll tie at ";
constexpr std::string_view winning_value_prefix = "Winning roll was ";
constexpr std::string_view withdrawn_prefix = " withdrew from Dicewatch round ";
constexpr std::string_view pass_request_prefix = "Please withdraw my roll for Dicewatch round ";
constexpr std::string_view pass_denial_prefix = "Your roll for Dicewatch round ";
constexpr std::string_view pass_denial_suffix = " could not be withdrawn.";

struct DuplicateRule {
    DuplicatePolicy policy;
    std::string_view text;
};

constexpr DuplicateRule duplicate_rules[] = {
    {DuplicatePolicy::First, ". First roll per player counts."},
    {DuplicatePolicy::Best, ". Best roll per player counts."},
    {DuplicatePolicy::Last, ". Last roll per player counts."},
};

bool ascii_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

bool valid_token(std::string_view token) {
    return (token.size() == 16 || token.size() == 24) &&
        std::all_of(token.begin(), token.end(), [](char c) {
            return ascii_digit(c) || (c >= 'a' && c <= 'f');
        });
}

bool remove_prefix(std::string_view& text, std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix) return false;
    text.remove_prefix(prefix.size());
    return true;
}

std::optional<std::string_view> read_cstring(std::string_view& bytes, std::size_t max_bytes) {
    const auto end = bytes.substr(0, max_bytes + 1).find('\0');
    if (end == std::string_view::npos) return std::nullopt;
    const auto field = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return field;
}

std::string_view read_word(std::string_view& text) {
    const auto end = text.find(' ');
    const auto word = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    return word;
}

template <typename Integer>
bool parse_number(std::string_view text, Integer& number) {
    if (text.empty()) return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

std::optional<std::uint64_t> read_round_number(std::string_view& text) {
    if (text.empty() || text.front() == '0') return std::nullopt;
    const auto digits = text.substr(0, text.find_first_not_of("0123456789"));
    std::uint64_t number = 0;
    if (!parse_number(digits, number)) return std::nullopt;
    text.remove_prefix(digits.size());
    return number;
}

std::optional<int> read_duration(std::string_view& text) {
    const auto number = read_word(text);
    int duration = 0;
    if (number.empty() || number.front() == '0' || !parse_number(number, duration) ||
        duration <= 0 || duration > max_duration_seconds ||
        !remove_prefix(text, duration == 1 ? "second." : "seconds.")) return std::nullopt;
    return duration;
}

std::optional<int> read_result_value(std::string_view text, std::string_view suffix) {
    if (text.size() <= suffix.size() || text.substr(text.size() - suffix.size()) != suffix) return std::nullopt;
    text.remove_suffix(suffix.size());
    int value = -1;
    if (!ascii_digit(text.front()) || (text.size() > 1 && text.front() == '0') ||
        !parse_number(text, value) || value < 0 || value > max_roll_value) return std::nullopt;
    return value;
}

bool read_close_result(std::string_view body, RoundNotice& notice) {
    if (body == no_eligible_rolls) return true;
    if (remove_prefix(body, winner_prefix)) {
        const auto player = read_word(body);
        if (!valid_chat_player(player) || !remove_prefix(body, "(")) return false;
        const auto value = read_result_value(body, ").");
        if (!value) return false;
        notice.player = player;
        notice.leader_value = *value;
        return true;
    }
    notice.tied = remove_prefix(body, tie_prefix);
    if (!notice.tied && !remove_prefix(body, winning_value_prefix)) return false;
    const auto value = read_result_value(body, ".");
    if (!value) return false;
    notice.leader_value = *value;
    return true;
}

// Control lines share the marker, followed by exactly one space and then the applicable payload.
std::optional<std::string_view> read_control_token(std::string_view& text) {
    if (text.size() > max_announcement_bytes || !remove_prefix(text, control_prefix)) return std::nullopt;
    const auto marker_end = text.find("] ");
    const auto token = text.substr(0, marker_end);
    if (marker_end == std::string_view::npos || !valid_token(token)) return std::nullopt;
    text.remove_prefix(marker_end + 2);
    return token;
}

bool valid_update(const IncomingUpdate& update) {
    if (!valid_token(update.token) || update.revision == 0 ||
        update.seconds < -1 || update.seconds > max_duration_seconds) return false;
    if (update.leader_value == -1) return update.leader.empty() && !update.tied;
    return update.leader_value >= 0 && update.leader_value <= max_roll_value &&
        (update.leader.empty() || valid_chat_player(update.leader));
}

} // namespace

bool valid_chat_player(std::string_view name) {
    return !name.empty() && name.size() <= max_channel_name_bytes && ascii_letter(name.front()) &&
        std::all_of(name.begin() + 1, name.end(), [](char c) {
            return ascii_letter(c) || ascii_digit(c) || c == '_';
        });
}

std::optional<ChannelMessageView> decode_channel_message(const std::uint8_t* data, std::size_t size) {
    constexpr auto max_packet_bytes = 2 * (max_channel_name_bytes + 1) + channel_header_bytes +
        max_channel_body_bytes + 1 + channel_trailer_bytes;
    if (!data || size > max_packet_bytes) return std::nullopt;
    std::string_view bytes(reinterpret_cast<const char*>(data), size);
    const auto sender = read_cstring(bytes, max_channel_name_bytes);
    const auto target = read_cstring(bytes, max_channel_name_bytes);
    if (!sender || !valid_chat_player(*sender) || !target || bytes.size() < channel_header_bytes) {
        return std::nullopt;
    }

    // Unknown u32, language u32, channel u32, five reserved bytes, language skill u32.
    std::uint32_t channel = 0;
    for (unsigned n = 0; n < 4; ++n) channel |= std::uint32_t(static_cast<unsigned char>(bytes[8 + n])) << (8 * n);
    bytes.remove_prefix(channel_header_bytes);
    const auto body = read_cstring(bytes, max_channel_body_bytes);
    // Modern Hailstone consumes the message NUL and treats the trailing fields as optional.
    if (!body || body->empty() || bytes.size() > channel_trailer_bytes) return std::nullopt;
    return ChannelMessageView{*sender, *target, *body, channel};
}

std::optional<AnnouncementChannel> notice_channel(std::uint32_t channel) {
    switch (channel) {
    case 0: return AnnouncementChannel::Guild;
    case 2: return AnnouncementChannel::Group;
    case 8: return AnnouncementChannel::Say;
    case 15: return AnnouncementChannel::Raid;
    default: return std::nullopt;
    }
}

AnnouncementText numbered_opening_announcement(const Round& round, std::uint64_t round_number) {
    if (round_number == 0) return {};
    const auto rule = std::find_if(std::begin(duplicate_rules), std::end(duplicate_rules),
        [&](const DuplicateRule& entry) { return entry.policy == round.settings.duplicates; });
    if (rule == std::end(duplicate_rules)) return {};
    auto text = opening_announcement(round);
    const auto suffix = ' ' + std::string(numbered_round_prefix) + std::to_string(round_number) + std::string(rule->text);
    if (!text.plain.empty()) text.plain += suffix;
    if (!text.with_item_link.empty()) text.with_item_link += suffix;
    return text;
}

AnnouncementText incoming_opening_announcement(const Round& round, std::string_view token) {
    if (!valid_token(token)) return {};
    auto text = opening_announcement(round);
    const auto marker = std::string(opening_marker) + std::string(token) + ']';
    if (!text.plain.empty()) text.plain += marker;
    if (!text.with_item_link.empty()) text.with_item_link += marker;
    return text;
}

std::optional<IncomingOpening> parse_incoming_opening(std::string_view body) {
    if (body.size() > max_announcement_bytes || !remove_prefix(body, opening_prefix)) return std::nullopt;
    std::string_view token;
    const auto marker_start = body.rfind(opening_marker);
    if (marker_start != std::string_view::npos && body.back() == ']') {
        token = body.substr(marker_start + opening_marker.size());
        token.remove_suffix(1);
        if (!valid_token(token)) return std::nullopt;
        body = body.substr(0, marker_start);
    }

    const auto command_at = body.rfind(command_separator);
    if (command_at == std::string_view::npos) return std::nullopt;
    const auto label = body.substr(0, command_at);
    auto rules = body.substr(command_at + command_separator.size());
    const auto range_end = rules.find(". ");
    if (range_end == std::string_view::npos) return std::nullopt;
    auto range_text = rules.substr(0, range_end);
    if (range_text.empty() || range_text.back() == ' ') return std::nullopt;
    rules.remove_prefix(range_end + 2);
    Range range;
    const auto first = read_word(range_text);
    if (range_text.empty()) {
        if (!parse_number(first, range.high)) return std::nullopt;
    } else if (!parse_number(first, range.low) || !parse_number(range_text, range.high)) {
        return std::nullopt;
    }
    if (!range.valid()) return std::nullopt;
    auto spec = parse_itemroll(std::to_string(range.low) + '-' + std::to_string(range.high) + ' ' + std::string(label));
    if (!spec.spec || (spec.spec->item && spec.spec->item->raw != label)) return std::nullopt;

    WinnerOrder order;
    if (remove_prefix(rules, "Highest roll wins.")) order = WinnerOrder::High;
    else if (remove_prefix(rules, "Lowest roll wins.")) order = WinnerOrder::Low;
    else return std::nullopt;

    IncomingOpening opening{std::string(token), std::move(*spec.spec), order, 0};
    if (remove_prefix(rules, " Ends in ")) {
        const auto duration = read_duration(rules);
        if (!duration) return std::nullopt;
        opening.duration_seconds = *duration;
    }

    if (rules.empty()) return opening;
    if (!token.empty() || !remove_prefix(rules, " ") || !remove_prefix(rules, numbered_round_prefix)) {
        return std::nullopt;
    }
    const auto round_number = read_round_number(rules);
    if (!round_number) return std::nullopt;
    const auto rule = std::find_if(std::begin(duplicate_rules), std::end(duplicate_rules),
        [&](const DuplicateRule& entry) { return entry.text == rules; });
    if (rule == std::end(duplicate_rules)) return std::nullopt;
    opening.round_number = *round_number;
    opening.duplicates = rule->policy;
    return opening;
}

std::optional<std::string> round_notice_text(const RoundNotice& notice) {
    if (notice.round_number == 0) return std::nullopt;
    const auto number = std::to_string(notice.round_number);
    const auto reference = std::string(numbered_round_prefix) + number;
    switch (notice.kind) {
    case RoundNoticeKind::Timer:
        if (notice.seconds == -1) return reference + std::string(no_timer);
        if (notice.seconds <= 0 || notice.seconds > max_duration_seconds) return std::nullopt;
        return reference + std::string(timer_prefix) + std::to_string(notice.seconds) +
            (notice.seconds == 1 ? " second." : " seconds.");
    case RoundNoticeKind::Closed: {
        const auto prefix = reference + std::string(close_prefix);
        if (notice.leader_value == -1 && notice.player.empty() && !notice.tied) return prefix + std::string(no_eligible_rolls);
        if (notice.leader_value < 0 || notice.leader_value > max_roll_value) return std::nullopt;
        const auto value = std::to_string(notice.leader_value);
        if (notice.tied) {
            if (!notice.player.empty()) return std::nullopt;
            return prefix + std::string(tie_prefix) + value + '.';
        }
        if (notice.player.empty()) return prefix + std::string(winning_value_prefix) + value + '.';
        if (!valid_chat_player(notice.player)) return std::nullopt;
        return prefix + std::string(winner_prefix) + notice.player + " (" + value + ").";
    }
    case RoundNoticeKind::Withdrawn:
        if (!valid_chat_player(notice.player)) return std::nullopt;
        return notice.player + std::string(withdrawn_prefix) + number + '.';
    case RoundNoticeKind::PassRequest:
        return std::string(pass_request_prefix) + number + '.';
    case RoundNoticeKind::PassDenied:
        return std::string(pass_denial_prefix) + number + std::string(pass_denial_suffix);
    }
    return std::nullopt;
}

std::optional<RoundNotice> parse_round_notice(std::string_view body) {
    if (body.size() > max_announcement_bytes) return std::nullopt;
    if (remove_prefix(body, numbered_round_prefix)) {
        const auto number = read_round_number(body);
        if (!number) return std::nullopt;
        if (body == no_timer) return RoundNotice{RoundNoticeKind::Timer, *number};
        if (remove_prefix(body, timer_prefix)) {
            const auto duration = read_duration(body);
            if (!duration || !body.empty()) return std::nullopt;
            return RoundNotice{RoundNoticeKind::Timer, *number, *duration};
        }
        if (remove_prefix(body, close_prefix)) {
            RoundNotice notice{RoundNoticeKind::Closed, *number};
            if (read_close_result(body, notice)) return notice;
        }
        return std::nullopt;
    }
    if (remove_prefix(body, pass_request_prefix)) {
        const auto number = read_round_number(body);
        if (number && body == ".") return RoundNotice{RoundNoticeKind::PassRequest, *number};
        return std::nullopt;
    }
    if (remove_prefix(body, pass_denial_prefix)) {
        const auto number = read_round_number(body);
        if (number && body == pass_denial_suffix) return RoundNotice{RoundNoticeKind::PassDenied, *number};
        return std::nullopt;
    }
    const auto withdrawn = body.find(withdrawn_prefix);
    if (withdrawn == std::string_view::npos) return std::nullopt;
    const auto player = body.substr(0, withdrawn);
    if (!valid_chat_player(player)) return std::nullopt;
    body.remove_prefix(withdrawn + withdrawn_prefix.size());
    const auto number = read_round_number(body);
    if (!number || body != ".") return std::nullopt;
    return RoundNotice{RoundNoticeKind::Withdrawn, *number, -1, -1, std::string(player)};
}

std::optional<std::string> incoming_update_text(const IncomingUpdate& update) {
    if (!valid_update(update)) return std::nullopt;
    return std::string(control_prefix) + update.token + "] " + std::to_string(update.revision) + ' ' +
        std::to_string(update.seconds) + ' ' + std::to_string(update.leader_value) + ' ' +
        (update.leader.empty() ? "-" : update.leader) + (update.tied ? " 1" : " 0");
}

std::optional<IncomingUpdate> parse_incoming_update(std::string_view body) {
    const auto token = read_control_token(body);
    if (!token) return std::nullopt;
    IncomingUpdate update{std::string(*token), 0, 0, 0, {}, false};
    if (!parse_number(read_word(body), update.revision) ||
        !parse_number(read_word(body), update.seconds) ||
        !parse_number(read_word(body), update.leader_value)) return std::nullopt;
    const auto leader = read_word(body);
    if (leader != "-") {
        if (!valid_chat_player(leader)) return std::nullopt;
        update.leader = std::string(leader);
    }
    if (body != "0" && body != "1") return std::nullopt;
    update.tied = body == "1";
    if (!valid_update(update)) return std::nullopt;
    return update;
}

std::optional<std::string> incoming_pass_command(std::string_view recipient, const IncomingPass& pass) {
    if (!valid_chat_player(recipient) || !valid_token(pass.token)) return std::nullopt;
    const char* result = nullptr;
    switch (pass.kind) {
    case IncomingPassKind::Request: result = "pass"; break;
    case IncomingPassKind::Accepted: result = "pass accepted"; break;
    case IncomingPassKind::Denied: result = "pass denied"; break;
    }
    if (!result) return std::nullopt;
    return "/tell " + std::string(recipient) + ' ' + std::string(control_prefix) + pass.token + "] " + result;
}

std::optional<IncomingPass> parse_incoming_pass(std::string_view body) {
    const auto token = read_control_token(body);
    if (!token) return std::nullopt;
    IncomingPassKind kind;
    if (body == "pass") kind = IncomingPassKind::Request;
    else if (body == "pass accepted") kind = IncomingPassKind::Accepted;
    else if (body == "pass denied") kind = IncomingPassKind::Denied;
    else return std::nullopt;
    return IncomingPass{std::string(*token), kind};
}

std::optional<std::string> incoming_pass_reply_text(std::string_view recipient, const IncomingPass& pass) {
    if (!valid_chat_player(recipient) || !valid_token(pass.token)) return std::nullopt;
    const char* result = nullptr;
    switch (pass.kind) {
    case IncomingPassKind::Request: break;
    case IncomingPassKind::Accepted: result = "pass accepted "; break;
    case IncomingPassKind::Denied: result = "pass denied "; break;
    }
    if (!result) return std::nullopt;
    return std::string(control_prefix) + pass.token + "] " + result + std::string(recipient);
}

std::optional<IncomingPassReply> parse_incoming_pass_reply(std::string_view body) {
    const auto token = read_control_token(body);
    if (!token) return std::nullopt;
    IncomingPassKind kind;
    if (remove_prefix(body, "pass accepted ")) kind = IncomingPassKind::Accepted;
    else if (remove_prefix(body, "pass denied ")) kind = IncomingPassKind::Denied;
    else return std::nullopt;
    if (!valid_chat_player(body)) return std::nullopt;
    return IncomingPassReply{{std::string(*token), kind}, std::string(body)};
}

} // namespace dicewatch
