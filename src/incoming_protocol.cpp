#include "incoming_protocol.hpp"

#include <algorithm>
#include <charconv>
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

    int duration = 0;
    if (!rules.empty()) {
        if (!remove_prefix(rules, " Ends in ") || !parse_number(read_word(rules), duration) ||
            duration <= 0 || duration > max_duration_seconds ||
            rules != (duration == 1 ? "second." : "seconds.")) return std::nullopt;
    }
    return IncomingOpening{std::string(token), std::move(*spec.spec), order, duration};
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
