#include "announcements.hpp"
#include "clipboard.hpp"
#include "incoming_protocol.hpp"
#include "ledger.hpp"
#include "raid_summary.hpp"
#include "rounds.hpp"
#include "hailstone_plugin.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

HAILSTONE_PLUGIN

namespace {
using namespace dicewatch;

constexpr int required_caps = HAILSTONE_CAP_READ | HAILSTONE_CAP_COMMANDS | HAILSTONE_CAP_PACKETS | HAILSTONE_CAP_UI;
constexpr std::uint16_t random_reply_opcode = 0x106b; // RoF2 OP_RandomReply
constexpr std::size_t random_reply_size = 12 + 64;
constexpr std::size_t command_size = 512;

enum class View { Ranked, Log, Both };
enum class AnnouncementEvent { Opened, Awarded };
enum class NoticeKind { Submitted, Copied, Blocked };
enum class Participation { Ready, Rolling, Unconfirmed, Rolled, Passing, Passed };

constexpr std::size_t max_incoming_rounds = 24;
constexpr std::size_t max_seen_openings = 256;
constexpr auto reply_wait = std::chrono::seconds(8);
constexpr auto keep_closed = std::chrono::minutes(2);
constexpr auto notice_lifetime = std::chrono::hours(2);
constexpr auto update_interval = std::chrono::milliseconds(650);
constexpr std::size_t view_page_size = 8;

struct Leader {
    int value = -1;
    std::string player;
    bool tied = false;

    bool operator==(const Leader& other) const {
        return value == other.value && player == other.player && tied == other.tied;
    }
};

struct IncomingRound {
    RoundId id = 0;
    IncomingOpening notice;
    std::optional<RollReference> reference;
    std::string organizer;
    AnnouncementChannel channel;
    Time stale_at;
    std::optional<Time> deadline;
    std::optional<Time> closed_at;
    std::uint64_t revision = 0;
    Leader leader;
    Tracker nearby;
    std::vector<std::string> withdrawn;
    Participation participation = Participation::Ready;
    int value = -1;
    Time waiting_until;
    bool host_closed = false;
    bool result_withheld = false;
    bool pass_requested = false;
    int requested_value = -1;
    std::string feedback;

    bool open(Time now) const {
        return !host_closed && now < stale_at && (!deadline || now < *deadline);
    }
};

struct ObservedOpening {
    std::string organizer;
    std::string token;
    RoundId number;
    Time forget_at;
};

struct HostedRound {
    RoundId id;
    RollReference reference;
    AnnouncementChannel channel;
    int last_announced;
    bool timer_changed = false;
    bool awaiting_opening = false;
    bool suppress_result = false;
    bool suppress_close = false;
};

struct PassResponse {
    std::string command;
    Time expires;
    std::optional<AnnouncementChannel> channel;
};

struct Preferences {
    Settings defaults;
    View view = View::Ranked;
    bool mini = false;
    AnnouncementSettings announcements;
    bool record_late = false;
};

struct AnnouncementNotice {
    AnnouncementEvent event;
    NoticeKind kind;
    std::string message;
    std::string status;
    std::uint64_t revision = 0;
};

struct Runtime {
    Tracker tracker;
    std::vector<IncomingRound> incoming;
    std::vector<ObservedOpening> seen_openings;
    std::vector<HostedRound> hosted;
    std::vector<PassResponse> pass_responses;
    Time next_update;
    Preferences preferences;
    std::filesystem::path profile;
    std::string character;
    std::string message;
    std::string session;
    std::vector<LedgerEntry> ledger;
    std::vector<std::string> pending_ledger;
    std::string ledger_load_error;
    std::string ledger_write_error;
    std::optional<AnnouncementNotice> announcement;
    std::uint64_t observed_history = 0;
    std::uint64_t ledger_revision = 0;
    std::uint64_t announcement_revision = 0;
    std::uint64_t view_changes = 0;
    std::uint64_t incoming_changes = 0;
    RoundId selected = 0;
    Time refresh_at;
    Time ledger_retry_at;
    bool open = false;
    bool online = false;
    bool zoning = false;
    bool initialized = false;
    bool error = false;
};

Runtime state;

enum class Panel { Round, New, Settings, Ledger, Discord, Results };
struct MainStamp {
    std::array<int, max_round_slots> timers{};
    std::uint64_t tracker = 0, settings = 0, ledger = 0;
    std::int64_t ranked_page = 1, log_page = 1;
    Panel panel = Panel::Round;
    bool open = false, ready = false, chat = false, clipboard = false;

    bool operator==(const MainStamp& other) const {
        return std::tie(timers, tracker, settings, ledger, ranked_page, log_page, panel, open, ready, chat, clipboard) ==
            std::tie(other.timers, other.tracker, other.settings, other.ledger, other.ranked_page, other.log_page,
                     other.panel, other.open, other.ready, other.chat, other.clipboard);
    }
};
struct CachedRanking {
    RoundId id = 0;
    std::uint64_t revision = 0;
    bool open = false;
    std::vector<Standing> standings;
    std::string leader;
    std::optional<std::string> summary;
};
struct AnnouncementPreviews {
    Settings defaults;
    std::string start, award;
};
struct MainView {
    std::optional<MainStamp> stamp;
    std::array<CachedRanking, max_round_slots> rankings;
    std::optional<AnnouncementPreviews> previews;
    Time next_clipboard_probe;
    bool clipboard = false;
    std::int64_t revision = 0;
};
struct IncomingStamp {
    std::array<int, max_incoming_rounds> timers{};
    std::uint64_t changes = 0;
    std::uint32_t shared = 0;
    bool ready = false, chat = false;

    bool operator==(const IncomingStamp& other) const {
        return std::tie(timers, changes, shared, ready, chat) ==
            std::tie(other.timers, other.changes, other.shared, other.ready, other.chat);
    }
};
MainView main_view;
std::optional<IncomingStamp> incoming_stamp;
std::int64_t incoming_content_revision = 0;

std::int64_t next_view_revision() {
    // Lua can survive a DLL replacement. Use a new clock-derived epoch instead of restarting at one.
    static std::int64_t last = 0;
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
    last = std::max<std::int64_t>(last + 1, now);
    return last;
}

bool roll_command_registered = false;
bool panel_command_registered = false;
bool dice_command_registered = false;
bool model_registered = false;
bool action_registered = false;
bool ledger_registered = false;
bool report_registered = false;
bool flags_registered = false;
bool view_registered = false;
RoundId next_incoming_id = 1;
std::uint64_t incoming_revision = 0;

std::optional<std::string_view> bounded_text(const char* text, std::size_t max) {
    if (!text) return std::nullopt;
    for (std::size_t size = 0; size <= max; ++size) {
        if (text[size] == '\0') return std::string_view(text, size);
    }
    return std::nullopt;
}

const char* duplicate_name(DuplicatePolicy policy) {
    switch (policy) {
    case DuplicatePolicy::Best: return "best";
    case DuplicatePolicy::Last: return "last";
    case DuplicatePolicy::First: return "first";
    }
    return "first";
}

const char* order_name(WinnerOrder order) {
    return order == WinnerOrder::Low ? "low" : "high";
}

const char* view_name(View view) {
    switch (view) {
    case View::Log: return "log";
    case View::Both: return "both";
    case View::Ranked: return "ranked";
    }
    return "ranked";
}

std::optional<View> read_view(std::string_view text) {
    if (text == "ranked") return View::Ranked;
    if (text == "log") return View::Log;
    if (text == "both") return View::Both;
    return std::nullopt;
}

std::optional<Settings> read_defaults(std::string_view duplicate, std::string_view order, std::int64_t duration) {
    Settings result;
    if (duplicate == "best") result.duplicates = DuplicatePolicy::Best;
    else if (duplicate == "last") result.duplicates = DuplicatePolicy::Last;
    else if (duplicate != "first") return std::nullopt;

    if (order == "low") result.order = WinnerOrder::Low;
    else if (order != "high") return std::nullopt;
    if (duration < 0 || duration > max_duration_seconds) return std::nullopt;
    result.duration_seconds = static_cast<int>(duration);
    return result;
}

std::optional<AnnouncementSettings> read_announcements(std::string_view start_mode, std::string_view start_channel,
                                                       std::string_view award_mode, std::string_view award_channel) {
    const auto first_mode = parse_announcement_mode(start_mode);
    const auto first_channel = parse_announcement_channel(start_channel);
    const auto last_mode = parse_announcement_mode(award_mode);
    const auto last_channel = parse_announcement_channel(award_channel);
    if (!first_mode || !first_channel || !last_mode || !last_channel) return std::nullopt;
    return AnnouncementSettings{*first_mode, *last_mode, *first_channel, *last_channel};
}

void note(std::string message, bool error = false) {
    if (state.message != message || state.error != error) ++state.view_changes;
    state.message = std::move(message);
    state.error = error;
}

void say(const std::string& message) {
    if (HAILSTONE_HOST_HAS(host, write_chat)) {
        const std::string line = "Dicewatch: " + message;
        host->write_chat(host->host, line.c_str(), 0);
    }
}

bool ready() {
    return state.initialized && state.online && HAILSTONE_HOST_HAS(host, caps) &&
        (host->caps(host->host) & required_caps) == required_caps;
}

bool chat_allowed() {
    return HAILSTONE_HOST_HAS(host, do_command) && HAILSTONE_HOST_HAS(host, caps) &&
        (host->caps(host->host) & HAILSTONE_CAP_CHAT) != 0;
}

const char* channel_title(AnnouncementChannel channel) {
    switch (channel) {
    case AnnouncementChannel::Raid: return "Raid say";
    case AnnouncementChannel::Group: return "Group";
    case AnnouncementChannel::Guild: return "Guild";
    case AnnouncementChannel::Say: return "Say";
    }
    return "Chat";
}

const char* chat_unavailable(AnnouncementChannel channel) {
    if (!chat_allowed()) return "Auto-send needs Hailstone chat permission. The message is ready to copy.";
    if (!state.online) return "Enter a zone to send chat. The message is ready to copy.";
    if (channel == AnnouncementChannel::Say) return nullptr;
    HailstonePlayer player{};
    player.size = sizeof player;
    if (!host->get_player(host->host, &player) || !player.in_zone || player.game_state != GAMESTATE_INGAME) {
        return "Chat channel availability is unknown. The message is ready to copy.";
    }
    switch (channel) {
    case AnnouncementChannel::Raid:
        return player.in_raid ? nullptr : "Raid say needs a raid. The message is ready to copy.";
    case AnnouncementChannel::Group:
        return player.in_group ? nullptr : "Group chat needs a group. The message is ready to copy.";
    case AnnouncementChannel::Guild: {
        HailstoneSpawn spawn{};
        spawn.size = sizeof spawn;
        if (!HAILSTONE_HOST_HAS(host, get_spawn) || !host->get_spawn(host->host, player.spawn_id, &spawn)) {
            return "Guild membership is unavailable. The message is ready to copy.";
        }
        return spawn.guild_id != 0 && spawn.guild_id != std::numeric_limits<std::uint32_t>::max() ? nullptr
            : "Guild chat needs a guild. The message is ready to copy.";
    }
    case AnnouncementChannel::Say: return nullptr;
    }
    return "Choose a chat channel. The message is ready to copy.";
}

std::optional<std::string> opening_command(const Round& round, AnnouncementChannel channel) {
    const auto text = referenced_opening_announcement(round);
    if (auto linked = chat_command(channel, text.with_item_link)) return linked;
    return chat_command(channel, text.plain);
}

void announce(AnnouncementEvent event, AnnouncementText message, const Round* opened = nullptr) {
    const auto& settings = state.preferences.announcements;
    const auto mode = event == AnnouncementEvent::Opened ? settings.start_mode : settings.award_mode;
    if (mode == AnnouncementMode::Off || message.plain.empty()) return;

    AnnouncementNotice result{event, NoticeKind::Blocked, std::move(message.plain), {}, ++state.announcement_revision};
    if (mode == AnnouncementMode::Copy) {
        if (write_clipboard(result.message)) {
            result.kind = NoticeKind::Copied;
            result.status = "Announcement copied to the clipboard.";
        } else {
            result.status = "The clipboard is unavailable. The announcement is ready for manual copy.";
        }
    } else {
        const auto channel = event == AnnouncementEvent::Opened ? settings.start_channel : settings.award_channel;
        if (const auto* error = chat_unavailable(channel)) {
            result.status = error;
        } else {
            std::optional<std::string> command;
            bool queued = false;
            if (opened && state.hosted.size() < max_round_slots + max_history_rounds) {
                command = opening_command(*opened, channel);
                if (command) {
                    auto reference = roll_reference(opened->spec);
                    queued = std::any_of(state.hosted.begin(), state.hosted.end(), [&](const HostedRound& earlier) {
                        return earlier.channel == channel && earlier.reference == reference;
                    });
                    state.hosted.push_back({opened->id, std::move(reference), channel,
                                            opened->settings.duration_seconds, false, queued});
                }
            }
            if (!command) command = chat_command(channel, message.with_item_link);
            if (!command) command = chat_command(channel, result.message);
            if (command) {
                if (!queued) host->do_command(host->host, command->c_str());
                result.kind = NoticeKind::Submitted;
                result.status = std::string(queued ? "Announcement queued for " : "Announcement submitted to ") +
                    channel_title(channel) + '.';
            } else {
                result.status = "This announcement is ready for manual copy.";
            }
        }
    }
    state.announcement = std::move(result);
    ++state.view_changes;
}

bool same_character(std::string_view a, std::string_view b) {
    const auto fold = [](char ch) { return ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch; };
    return a.size() == b.size() &&
        std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return fold(x) == fold(y); });
}

void tick_incoming(Time now) {
    bool changed = false;
    for (auto& round : state.incoming) {
        if (now >= round.waiting_until) {
            if (round.participation == Participation::Rolling) {
                round.participation = Participation::Unconfirmed;
                round.feedback = "No roll reply received. This roll stays locked.";
                changed = true;
            } else if (round.participation == Participation::Passing) {
                round.participation = Participation::Rolled;
                round.feedback = "Pass was not confirmed. You can retry while the round is open.";
                changed = true;
            }
        }
        if (!round.open(now) && !round.closed_at) {
            round.closed_at = now;
            changed = true;
        }
    }
    const auto previous_size = state.incoming.size();
    state.incoming.erase(std::remove_if(state.incoming.begin(), state.incoming.end(), [now](const IncomingRound& round) {
        return round.closed_at && now - *round.closed_at >= keep_closed;
    }), state.incoming.end());
    state.seen_openings.erase(std::remove_if(state.seen_openings.begin(), state.seen_openings.end(),
        [now](const ObservedOpening& seen) { return now >= seen.forget_at; }), state.seen_openings.end());
    if (changed || previous_size != state.incoming.size()) ++state.incoming_changes;
}

const Round* find_hosted_source(RoundId id) {
    if (const auto* round = state.tracker.find(id)) return round;
    const auto& history = state.tracker.history();
    const auto previous = std::find_if(history.begin(), history.end(), [id](const Round& round) {
        return round.id == id;
    });
    return previous == history.end() ? nullptr : &*previous;
}

Leader ranked_leader(const std::vector<Standing>& ranked) {
    if (ranked.empty()) return {};
    const auto& first = ranked.front();
    return {first.value, valid_chat_player(first.player) ? first.player : std::string{},
            ranked.size() > 1 && ranked[1].rank == 1};
}

std::optional<std::string> round_tell(std::string_view recipient, const std::optional<std::string>& body) {
    if (!valid_chat_player(recipient) || !body) return std::nullopt;
    return "/tell " + std::string(recipient) + ' ' + *body;
}

void flush_notices(Time now) {
    if (state.pass_responses.empty() && state.hosted.empty()) return;
    if (now < state.next_update || !ready() || !chat_allowed()) return;
    state.pass_responses.erase(std::remove_if(state.pass_responses.begin(), state.pass_responses.end(),
        [now](const PassResponse& response) { return now >= response.expires; }), state.pass_responses.end());
    const auto response = std::find_if(state.pass_responses.begin(), state.pass_responses.end(),
        [](const PassResponse& queued) { return !queued.channel || !chat_unavailable(*queued.channel); });
    if (response != state.pass_responses.end()) {
        auto command = std::move(response->command);
        state.pass_responses.erase(response);
        state.next_update = now + update_interval;
        host->do_command(host->host, command.c_str());
        return;
    }

    const auto& settings = state.preferences.announcements;
    for (auto it = state.hosted.begin(); it != state.hosted.end();) {
        const auto* round = find_hosted_source(it->id);
        const bool winner = settings.announce_winner && !it->suppress_result;
        const bool countdown = settings.announce_countdown && !it->suppress_close;
        if (!round || (!round->open() && (it->awaiting_opening || (!winner && !countdown)))) {
            it = state.hosted.erase(it);
            continue;
        }
        const int remaining = round->remaining_seconds(now).value_or(-1);
        const bool reminder = round->open() && !it->awaiting_opening && !it->timer_changed;
        if (reminder && (!countdown || !countdown_due(it->last_announced, remaining))) {
            ++it;
            continue;
        }
        if (chat_unavailable(it->channel)) {
            ++it;
            continue;
        }
        std::optional<std::string> command;
        if (it->awaiting_opening) {
            Round opening;
            opening.spec = round->spec;
            opening.settings = round->settings;
            opening.settings.duration_seconds = std::max(remaining, 0);
            opening.deadline = round->deadline;
            command = opening_command(opening, it->channel);
            it->awaiting_opening = false;
        } else if (reminder) {
            if (const auto text = countdown_text(it->reference, remaining)) command = chat_command(it->channel, *text);
        } else {
            ReferencedNotice notice{RoundNoticeKind::Timer, it->reference, -1, -1, {}, false, -1};
            if (round->open()) {
                notice.seconds = remaining;
            } else if (!winner) {
                notice.kind = RoundNoticeKind::ClosedOnly;
            } else {
                const auto leader = ranked_leader(round->standings());
                notice.kind = RoundNoticeKind::Closed;
                notice.leader_value = leader.value;
                if (!leader.tied) notice.player = leader.player;
                notice.tied = leader.tied;
            }
            if (const auto text = referenced_notice_text(notice)) command = chat_command(it->channel, *text);
        }
        it->last_announced = remaining;
        it->timer_changed = false;
        if (round->open()) ++it;
        else it = state.hosted.erase(it);
        if (command) {
            state.next_update = now + update_interval;
            host->do_command(host->host, command->c_str());
            return;
        }
    }
}

void receive_opening(IncomingOpening notice, std::string_view sender, AnnouncementChannel channel, Time now) {
    tick_incoming(now);
    std::optional<RollReference> reference;
    if (notice.referenced) reference = roll_reference(notice.spec);
    const auto same_notice = [&](const IncomingRound& round) {
        if (!same_character(round.organizer, sender)) return false;
        if (!notice.token.empty()) return round.notice.token == notice.token;
        if (notice.round_number) return round.notice.round_number == notice.round_number && round.channel == channel;
        return !reference && !round.reference && round.notice.token.empty() && !round.notice.round_number &&
            round.channel == channel && round.open(now) && round.notice.spec.range == notice.spec.range &&
            round.notice.spec.label == notice.spec.label;
    };
    if (std::any_of(state.incoming.begin(), state.incoming.end(), same_notice)) return;
    if ((!notice.token.empty() || notice.round_number) && std::any_of(state.seen_openings.begin(), state.seen_openings.end(),
            [&](const ObservedOpening& seen) {
                return seen.token == notice.token && seen.number == notice.round_number &&
                    same_character(seen.organizer, sender);
            })) return;

    if (reference) {
        for (auto& earlier : state.incoming) {
            if (!(earlier.notice.spec.range == reference->range) || !same_character(earlier.organizer, sender) ||
                earlier.closed_at) continue;
            earlier.stale_at = now;
            earlier.closed_at = now;
        }
    }

    if (state.incoming.size() >= max_incoming_rounds) {
        const auto closed = std::find_if(state.incoming.begin(), state.incoming.end(), [now](const IncomingRound& round) {
            return !round.open(now);
        });
        if (closed == state.incoming.end()) return;
        state.incoming.erase(closed);
    }

    if (!notice.token.empty() || notice.round_number) {
        if (state.seen_openings.size() == max_seen_openings) state.seen_openings.erase(state.seen_openings.begin());
        state.seen_openings.push_back({std::string(sender), notice.token, notice.round_number,
                                       now + notice_lifetime + keep_closed});
    }
    IncomingRound round{};
    round.id = next_incoming_id++;
    round.notice = std::move(notice);
    round.reference = std::move(reference);
    round.organizer = sender;
    round.channel = channel;
    round.stale_at = now + notice_lifetime;
    if (round.notice.duration_seconds > 0) round.deadline = now + std::chrono::seconds(round.notice.duration_seconds);
    if (round.notice.token.empty()) {
        const auto local = round.nearby.start(round.notice.spec, {round.notice.duplicates, round.notice.order, 0}, now);
        if (!local.id) return;
    }
    state.incoming.push_back(std::move(round));
    ++incoming_revision;
    ++state.incoming_changes;
}

void receive_update(const IncomingUpdate& update, std::string_view sender, AnnouncementChannel channel, Time now) {
    for (auto& round : state.incoming) {
        if (round.notice.token != update.token || round.channel != channel || !same_character(round.organizer, sender) ||
            round.host_closed || update.revision <= round.revision) continue;
        const auto range = round.notice.spec.range;
        if (update.leader_value != -1 && (update.leader_value < range.low || update.leader_value > range.high)) return;
        round.revision = update.revision;
        round.leader = {update.leader_value, update.leader, update.tied};
        round.host_closed = update.seconds == 0;
        round.stale_at = now + notice_lifetime;
        round.deadline = update.seconds > 0 ? std::optional<Time>(now + std::chrono::seconds(update.seconds)) : std::nullopt;
        if (round.host_closed) round.closed_at = now;
        else round.closed_at.reset();
        ++state.incoming_changes;
        return;
    }
}

void receive_pass_request(const ReferencedNotice& request, std::string_view sender, Time now) {
    if (!chat_allowed() || state.pass_responses.size() >= 2 * max_incoming_rounds) return;
    const auto hosted = std::find_if(state.hosted.rbegin(), state.hosted.rend(), [&](const HostedRound& round) {
        return !round.awaiting_opening && round.reference == request.reference;
    });
    if (hosted == state.hosted.rend()) return;

    const auto matches_roll = [&](const Roll& roll) {
        return roll.status != RollStatus::Late && roll.value == request.roll_value && same_character(roll.player, sender);
    };
    const auto cutoff = std::chrono::duration_cast<std::chrono::seconds>(
        (std::chrono::system_clock::now() - notice_lifetime - keep_closed).time_since_epoch()).count();
    // A late request must not withdraw a fresh roll when an item and range are reused.
    const auto previous_matches = [&](const Round& round) {
        return round.spec.range == request.reference.range && roll_reference(round.spec) == request.reference &&
            std::any_of(round.rolls.begin(), round.rolls.end(), matches_roll);
    };
    const auto* round = state.tracker.find(hosted->id);
    const bool counted = round && round->open() && std::any_of(round->rolls.begin(), round->rolls.end(), [&](const Roll& roll) {
        return matches_roll(roll) && (roll.status == RollStatus::Counted || roll.status == RollStatus::Passed);
    });
    const bool ambiguous = std::any_of(state.tracker.history().begin(), state.tracker.history().end(), [&](const Round& old) {
        return old.id != hosted->id && old.ended_at && now - *old.ended_at <= notice_lifetime + keep_closed && previous_matches(old);
    }) || std::any_of(state.ledger.begin(), state.ledger.end(), [&](const LedgerEntry& old) {
        return (old.session != state.session || old.round.id != hosted->id) && old.ended_unix >= cutoff && previous_matches(old.round);
    });
    const bool accepted = counted && !ambiguous &&
        !chat_unavailable(hosted->channel) && state.tracker.withdraw(hosted->id, sender, now);
    const ReferencedNotice notice{accepted ? RoundNoticeKind::Withdrawn : RoundNoticeKind::PassDenied,
        request.reference, -1, -1, accepted ? std::string(sender) : std::string{}, false, accepted ? -1 : request.roll_value};
    const auto text = referenced_notice_text(notice);
    const auto command = accepted ? (text ? chat_command(hosted->channel, *text) : std::nullopt) : round_tell(sender, text);
    if (command && std::none_of(state.pass_responses.begin(), state.pass_responses.end(),
                                 [&](const PassResponse& queued) { return queued.command == *command; })) {
        state.pass_responses.push_back({*command, now + reply_wait + keep_closed,
            accepted ? std::optional(hosted->channel) : std::nullopt});
    }
}

void finish_pass(IncomingRound& round, bool accepted) {
    if (!round.pass_requested || round.participation == Participation::Passed) return;
    if (accepted) {
        round.participation = Participation::Passed;
        round.feedback.clear();
    } else {
        round.participation = Participation::Rolled;
        round.feedback = "Organizer could not withdraw your roll.";
    }
    ++state.incoming_changes;
}

void receive_pass_reply(const IncomingPassReply& reply, std::string_view sender, AnnouncementChannel channel) {
    if (!same_character(reply.recipient, state.character)) return;
    const auto& pass = reply.pass;
    for (auto& round : state.incoming) {
        if (round.notice.token != pass.token || round.channel != channel || !same_character(round.organizer, sender) ||
            !round.pass_requested || round.participation == Participation::Passed) continue;
        if (pass.kind == IncomingPassKind::Accepted) {
            if (same_character(round.leader.player, state.character)) round.leader = {};
        }
        finish_pass(round, pass.kind == IncomingPassKind::Accepted);
        return;
    }
}

template <typename Notice>
void apply_round_notice(IncomingRound& round, const Notice& notice, Time now) {
    switch (notice.kind) {
    case RoundNoticeKind::Timer:
        if (round.host_closed || now >= round.stale_at) return;
        round.deadline = notice.seconds < 0 ? std::nullopt : std::optional(now + std::chrono::seconds(notice.seconds));
        round.stale_at = now + notice_lifetime;
        round.closed_at.reset();
        break;
    case RoundNoticeKind::ClosedOnly:
    case RoundNoticeKind::Closed:
        if (round.host_closed || (notice.leader_value != -1 &&
            (notice.leader_value < round.notice.spec.range.low || notice.leader_value > round.notice.spec.range.high))) return;
        round.result_withheld = notice.kind == RoundNoticeKind::ClosedOnly;
        if (!round.result_withheld) round.leader = {notice.leader_value, notice.player, notice.tied};
        round.host_closed = true;
        round.closed_at = now;
        break;
    case RoundNoticeKind::Withdrawn:
        if (round.host_closed) return;
        if (same_character(notice.player, state.character)) finish_pass(round, true);
        if (round.withdrawn.size() >= max_rolls_per_round ||
            std::any_of(round.withdrawn.begin(), round.withdrawn.end(), [&](const std::string& player) {
                return same_character(player, notice.player);
            })) return;
        round.withdrawn.push_back(notice.player);
        if (const auto& local = round.nearby.rounds(); !local.empty() &&
            round.nearby.withdraw(local.front().id, notice.player, now)) {
            round.leader = ranked_leader(local.front().standings());
        }
        break;
    case RoundNoticeKind::PassDenied:
        finish_pass(round, false);
        return;
    case RoundNoticeKind::PassRequest:
        return;
    }
    ++state.incoming_changes;
}

void receive_round_notice(const RoundNotice& notice, std::string_view sender,
                          std::optional<AnnouncementChannel> channel, Time now) {
    if (channel.has_value() == (notice.kind == RoundNoticeKind::PassDenied)) return;
    const auto round = std::find_if(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& incoming) {
        return incoming.notice.round_number == notice.round_number && same_character(incoming.organizer, sender) &&
            (!channel || incoming.channel == *channel);
    });
    if (round != state.incoming.end()) apply_round_notice(*round, notice, now);
}

void receive_referenced_notice(const ReferencedNotice& notice, std::string_view sender,
                               std::optional<AnnouncementChannel> channel, Time now) {
    if (channel.has_value() == (notice.kind == RoundNoticeKind::PassDenied)) return;
    const auto round = std::find_if(state.incoming.rbegin(), state.incoming.rend(), [&](const IncomingRound& incoming) {
        return incoming.reference && *incoming.reference == notice.reference && same_character(incoming.organizer, sender) &&
            (!channel || incoming.channel == *channel);
    });
    if (round == state.incoming.rend() || (!channel && round->requested_value != notice.roll_value)) return;
    apply_round_notice(*round, notice, now);
}

bool same_range_is_hosted(Range range, Time now) {
    return std::any_of(state.tracker.rounds().begin(), state.tracker.rounds().end(), [=](const Round& round) {
        return round.open() && (!round.deadline || now < *round.deadline) && round.spec.range == range;
    });
}

bool range_is_shared(const IncomingRound& row, Time now) {
    return same_range_is_hosted(row.notice.spec.range, now) ||
        std::any_of(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& round) {
            const bool awaiting = round.participation == Participation::Rolling && now < round.waiting_until;
            return round.id != row.id && round.notice.spec.range == row.notice.spec.range && (round.open(now) || awaiting);
        });
}

void receive_roll(std::string_view name, Range range, int value, Time now) {
    if (!valid_chat_player(name)) return;
    const bool self = same_character(name, state.character);
    IncomingRound* match = nullptr;
    if (self) {
        // An outstanding click retains its range even if another organizer announces it before the reply arrives.
        const auto pending = std::find_if(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& round) {
            return round.participation == Participation::Rolling && now < round.waiting_until &&
                round.notice.spec.range == range;
        });
        if (pending != state.incoming.end()) match = &*pending;
    }
    if (!match) {
        const auto visible = std::find_if(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& round) {
            return round.open(now) && round.notice.spec.range == range;
        });
        if (visible == state.incoming.end() || range_is_shared(*visible, now)) return;
        match = &*visible;
    }
    if (self && (match->participation == Participation::Ready || match->participation == Participation::Rolling ||
                 match->participation == Participation::Unconfirmed)) {
        match->value = value;
        match->participation = Participation::Rolled;
        match->feedback.clear();
        ++state.incoming_changes;
    }
    if (!match->open(now) || match->nearby.rounds().empty() ||
        std::any_of(match->withdrawn.begin(), match->withdrawn.end(), [&](const std::string& previous) {
            return same_character(name, previous);
        })) return;
    const auto& local = match->nearby.rounds().front();
    const auto revision = local.ranking_revision;
    if (match->nearby.ingest(name, range, value, now) && local.ranking_revision != revision) {
        const auto ranked = local.standings();
        match->leader = ranked_leader(ranked);
        if (self && match->participation == Participation::Rolled) {
            const auto counted = std::find_if(ranked.begin(), ranked.end(), [&](const Standing& standing) {
                return same_character(standing.player, name);
            });
            if (counted != ranked.end()) match->value = counted->value;
        }
        ++state.incoming_changes;
    }
}

void receive_chat(const ChannelMessageView& message, Time now) {
    if (!valid_chat_player(message.sender) || same_character(message.sender, state.character)) return;
    const auto channel = notice_channel(message.channel);
    if (channel) {
        if (auto notice = parse_incoming_opening(message.body)) {
            receive_opening(std::move(*notice), message.sender, *channel, now);
        } else if (const auto update = parse_incoming_update(message.body)) {
            receive_update(*update, message.sender, *channel, now);
        } else if (const auto reply = parse_incoming_pass_reply(message.body)) {
            receive_pass_reply(*reply, message.sender, *channel);
        } else if (const auto referenced = parse_referenced_notice(message.body)) {
            receive_referenced_notice(*referenced, message.sender, channel, now);
        } else if (const auto lifecycle = parse_round_notice(message.body)) {
            receive_round_notice(*lifecycle, message.sender, channel, now);
        }
    } else if (message.channel == tell_channel && same_character(message.target, state.character)) {
        if (const auto referenced = parse_referenced_notice(message.body)) {
            if (referenced->kind == RoundNoticeKind::PassRequest) receive_pass_request(*referenced, message.sender, now);
            else receive_referenced_notice(*referenced, message.sender, std::nullopt, now);
        } else if (const auto notice = parse_round_notice(message.body)) {
            receive_round_notice(*notice, message.sender, std::nullopt, now);
        }
    }
}

std::filesystem::path current_profile() {
    if (!HAILSTONE_HOST_HAS(host, character_config_dir)) return {};
    std::array<char, 4096> path{};
    const int length = host->character_config_dir(host->host, path.data(), path.size());
    if (length <= 0 || static_cast<std::size_t>(length) >= path.size() || path[length] != '\0') return {};
    return std::filesystem::path(path.data());
}

Preferences load_preferences(const std::filesystem::path& profile) {
    const auto file = profile / "dicewatch-settings.txt";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(file, ec))) return {};

    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    std::array<char, 128> buffer{};
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (!in.eof() || in.bad() || in.gcount() <= 0) return {};

    std::istringstream line(std::string(buffer.data(), static_cast<std::size_t>(in.gcount())));
    std::string version, duplicate, order, view, extra;
    int duration, mini;
    if (!(line >> version >> duplicate >> order >> duration >> view >> mini) ||
        (version != "dicewatch1" && version != "dicewatch2" && version != "dicewatch3" && version != "dicewatch4") ||
        (mini != 0 && mini != 1)) return {};
    const auto settings = read_defaults(duplicate, order, duration);
    const auto layout = read_view(view);
    if (!settings || !layout) return {};
    Preferences preferences{*settings, *layout, mini != 0, {}};
    if (version != "dicewatch1") {
        std::string start_mode, start_channel, award_mode, award_channel;
        if (!(line >> start_mode >> start_channel >> award_mode >> award_channel)) return {};
        const auto announcements = read_announcements(start_mode, start_channel, award_mode, award_channel);
        if (!announcements) return {};
        preferences.announcements = *announcements;
    }
    if (version == "dicewatch3" || version == "dicewatch4") {
        int announce_winner;
        if (!(line >> announce_winner) || (announce_winner != 0 && announce_winner != 1)) return {};
        preferences.announcements.announce_winner = announce_winner != 0;
    }
    if (version == "dicewatch4" && !(line >> preferences.announcements.announce_countdown >> preferences.record_late)) return {};
    return (line >> extra) ? Preferences{} : preferences;
}

bool save_preferences() {
    if (state.profile.empty()) return false;
    const auto destination = state.profile / "dicewatch-settings.txt";
    // A separate temporary directory gives concurrent client instances exclusive files.
    const auto nonce = std::to_string(Clock::now().time_since_epoch().count());
    const auto temporary = state.profile / (".dicewatch-" + nonce);
    std::error_code ec;
    if (!std::filesystem::create_directory(temporary, ec)) return false;
    const auto staging = temporary / "settings";
    bool saved = false;
    {
        std::ofstream out(staging, std::ios::binary | std::ios::trunc);
        const auto& preferences = state.preferences;
        const auto& announcements = preferences.announcements;
        out << "dicewatch4 " << duplicate_name(preferences.defaults.duplicates) << ' '
            << order_name(preferences.defaults.order) << ' ' << preferences.defaults.duration_seconds << ' '
            << view_name(preferences.view) << ' ' << static_cast<int>(preferences.mini) << ' '
            << announcement_mode_name(announcements.start_mode) << ' ' << announcement_channel_name(announcements.start_channel) << ' '
            << announcement_mode_name(announcements.award_mode) << ' ' << announcement_channel_name(announcements.award_channel) << ' '
            << static_cast<int>(announcements.announce_winner) << ' '
            << static_cast<int>(announcements.announce_countdown) << ' ' << static_cast<int>(preferences.record_late) << '\n';
        out.close();
        if (out) {
            std::filesystem::rename(staging, destination, ec);
            saved = !ec;
        }
    }
    std::filesystem::remove(staging, ec);
    std::filesystem::remove(temporary, ec);
    return saved;
}

std::string new_session() {
    constexpr std::string_view hex = "0123456789abcdef";
    std::random_device random;
    std::string token;
    token.reserve(32);
    for (int word = 0; word < 4; ++word) {
        const auto value = static_cast<std::uint32_t>(random());
        for (int shift = 28; shift >= 0; shift -= 4) token.push_back(hex[(value >> shift) & 15]);
    }
    return token;
}

std::string ledger_key(RoundId id) {
    return state.session + '-' + std::to_string(id);
}

auto find_ledger(std::string_view key) {
    return std::find_if(state.ledger.begin(), state.ledger.end(), [&](const LedgerEntry& entry) {
        return entry.key == key;
    });
}

std::string local_date(std::int64_t unix_time) {
    const auto time = static_cast<std::time_t>(unix_time);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &time) != 0) return {};
#else
    if (!localtime_r(&time, &local)) return {};
#endif
    std::array<char, 32> date{};
    if (std::strftime(date.data(), date.size(), "%Y-%m-%d %H:%M", &local) == 0) return {};
    return date.data();
}

void sync_ledger(Time now, bool flush = false) {
    if (state.session.empty()) return;
    const auto revision = state.tracker.history_revision();
    const bool changed = state.observed_history != revision;
    if (!changed && (state.pending_ledger.empty() || (!flush && now < state.ledger_retry_at))) return;

    if (changed) {
        const auto& settings = state.preferences.announcements;
        for (auto& hosted : state.hosted) {
            const auto* round = find_hosted_source(hosted.id);
            if (!round || round->open()) continue;
            if (!settings.announce_winner) hosted.suppress_result = true;
            if (!settings.announce_countdown) hosted.suppress_close = true;
        }
        const auto wall = std::chrono::system_clock::now();
        const auto sync_round = [&](const Round& round, bool insert) {
            const auto key = ledger_key(round.id);
            const auto entry = find_ledger(key);
            if (entry == state.ledger.end()) {
                if (!insert) return;
                const auto elapsed = std::max(Clock::duration::zero(), now - *round.ended_at);
                const auto ended = std::chrono::duration_cast<std::chrono::seconds>((wall - elapsed).time_since_epoch());
                state.ledger.insert(state.ledger.begin(), LedgerEntry{key, state.session, ended.count(), round, {}});
            } else {
                // Once closed, only the audit log can grow. Keep the original timestamp and any award.
                if (entry->round.rolls.size() == round.rolls.size() && entry->round.dropped_rolls == round.dropped_rolls) return;
                entry->round = round;
            }
            if (std::find(state.pending_ledger.begin(), state.pending_ledger.end(), key) == state.pending_ledger.end()) {
                state.pending_ledger.push_back(key);
            }
        };
        for (auto it = state.tracker.history().rbegin(); it != state.tracker.history().rend(); ++it) {
            sync_round(*it, true);
        }
        // A visible slot can outlive the short history when another range is reused repeatedly.
        if (state.tracker.history().size() == max_history_rounds) {
            for (const auto& round : state.tracker.rounds()) if (!round.open()) sync_round(round, false);
        }
        state.observed_history = revision;
    }

    const auto previous_error = state.ledger_write_error;
    state.ledger_write_error.clear();
    state.pending_ledger.erase(std::remove_if(state.pending_ledger.begin(), state.pending_ledger.end(), [](const std::string& key) {
        const auto entry = find_ledger(key);
        if (entry == state.ledger.end()) return true;
        auto error = save_ledger_entry(state.profile, *entry);
        if (error.empty()) return true;
        state.ledger_write_error = std::move(error);
        return false;
    }), state.pending_ledger.end());
    state.ledger_retry_at = now + std::chrono::seconds(3);

    if (state.ledger.size() > max_ledger_entries) {
        state.ledger.resize(max_ledger_entries);
        const auto pending = std::remove_if(state.pending_ledger.begin(), state.pending_ledger.end(), [](const std::string& key) {
            return find_ledger(key) == state.ledger.end();
        });
        if (pending != state.pending_ledger.end()) {
            state.ledger_write_error = "Some older rounds could not be saved before the ledger reached its display limit.";
            state.pending_ledger.erase(pending, state.pending_ledger.end());
        }
    }
    if (changed || previous_error != state.ledger_write_error) ++state.ledger_revision;
}

void leave_game() {
    sync_ledger(Clock::now(), true);
    state.online = false;
    state.open = false;
    state.tracker = {};
    state.incoming.clear();
    state.seen_openings.clear();
    state.hosted.clear();
    state.pass_responses.clear();
    state.next_update = {};
    state.preferences = {};
    state.profile.clear();
    state.character.clear();
    state.session.clear();
    state.ledger.clear();
    state.pending_ledger.clear();
    state.ledger_load_error.clear();
    state.ledger_write_error.clear();
    state.announcement.reset();
    state.observed_history = 0;
    state.ledger_revision = 0;
    state.announcement_revision = 0;
    state.view_changes = 0;
    state.incoming_changes = 0;
    main_view = {};
    incoming_stamp.reset();
    state.selected = 0;
    state.refresh_at = {};
    state.ledger_retry_at = {};
    state.zoning = false;
    state.message.clear();
    state.error = false;
}

void refresh_character() {
    state.online = false;
    if (state.zoning || !HAILSTONE_HOST_HAS(host, get_player) ||
        !(host->caps(host->host) & HAILSTONE_CAP_READ)) return;
    HailstonePlayer player{};
    player.size = sizeof player;
    if (!host->get_player(host->host, &player) || !player.spawn_id || !player.in_zone ||
        player.game_state != GAMESTATE_INGAME) return;
    const auto name_end = std::find(std::begin(player.name), std::end(player.name), '\0');
    if (name_end == std::end(player.name) || name_end == std::begin(player.name)) return;
    std::string name(std::begin(player.name), name_end);
    auto profile = current_profile();
    if (state.character != name || state.profile != profile) {
        leave_game();
        state.character = std::move(name);
        state.profile = std::move(profile);
        state.session = new_session();
        if (!state.profile.empty()) {
            state.preferences = load_preferences(state.profile);
            auto ledger = load_ledger(state.profile);
            state.ledger = std::move(ledger.entries);
            state.ledger_load_error = std::move(ledger.error);
        } else {
            state.ledger_load_error = "The character profile is unavailable. New rounds can only be kept for this session.";
        }
    }
    state.online = true;
}

const char* status(const Round& round) {
    if (round.open()) return "Rolling";
    return round.end_reason == EndReason::Timed ? "Auto-ended" : "Ended";
}

const char* roll_status(RollStatus value) {
    if (value == RollStatus::Duplicate) return "Duplicate";
    if (value == RollStatus::Replaced) return "Replaced";
    if (value == RollStatus::Passed) return "Passed";
    if (value == RollStatus::Late) return "Late";
    return "Counted";
}

std::string range_label(Range range) {
    return std::to_string(range.low) + "–" + std::to_string(range.high);
}

std::string leading_text(const Round& round, const std::vector<Standing>& standings) {
    if (standings.empty()) return round.open() ? "Waiting for rolls" : "No eligible rolls";
    const auto tied = std::count_if(standings.begin(), standings.end(), [](const Standing& row) { return row.rank == 1; });
    std::string result = tied > 1 ? "Tie: " : round.open() ? "Leader: " : "Winner: ";
    for (std::ptrdiff_t n = 0; n < std::min<std::ptrdiff_t>(tied, 4); ++n) {
        if (n) result += ", ";
        result += standings[static_cast<std::size_t>(n)].player;
    }
    if (tied > 4) result += " +" + std::to_string(tied - 4);
    result += " · " + std::to_string(standings.front().value);
    return result;
}

std::string summarize(const Round& round, const std::vector<Standing>& standings, const std::string& leader) {
    constexpr std::size_t visible_rows = 40;
    std::string text = round.spec.label + " (" + range_label(round.spec.range) + ")\n" + leader + "\n";
    for (std::size_t n = 0; n < std::min(standings.size(), visible_rows); ++n) {
        const auto& entry = standings[n];
        text += "\n" + std::to_string(entry.rank) + ". " + entry.player + " — " + std::to_string(entry.value);
    }
    if (standings.size() > visible_rows) text += "\n\n+" + std::to_string(standings.size() - visible_rows) + " more players";
    return text;
}

class Output {
public:
    explicit Output(HailstoneOut* out) : out_(out) {}
    void table(const char* key = nullptr) {
        field(key);
        host->out_begin_table(host->host, out_);
    }
    void array(const char* key) {
        field(key);
        host->out_begin_array(host->host, out_);
    }
    void close() { host->out_end(host->host, out_); }
    void string(const char* key, const char* value) {
        field(key);
        const HailstoneValue data{HAILSTONE_STRING, 0, 0, value};
        host->out_value(host->host, out_, &data);
    }
    void string(const char* key, const std::string& value) { string(key, value.c_str()); }
    void integer(const char* key, std::int64_t value) {
        field(key);
        const HailstoneValue data{HAILSTONE_INT, value, 0, nullptr};
        host->out_value(host->host, out_, &data);
    }
    void boolean(const char* key, bool value) {
        field(key);
        const HailstoneValue data{HAILSTONE_BOOL, value ? 1 : 0, 0, nullptr};
        host->out_value(host->host, out_, &data);
    }
private:
    void field(const char* key) { if (key) host->out_key(host->host, out_, key); }
    HailstoneOut* out_;
};

int action_reply(HailstoneOut* out, bool ok, const std::string& message) {
    Output output(out);
    output.table();
    output.boolean("ok", ok);
    output.string("message", message);
    output.close();
    return 1;
}

const char* participation_name(Participation value) {
    switch (value) {
    case Participation::Ready: return "ready";
    case Participation::Rolling: return "rolling";
    case Participation::Unconfirmed: return "unconfirmed";
    case Participation::Rolled: return "rolled";
    case Participation::Passing: return "passing";
    case Participation::Passed: return "passed";
    }
    return "ready";
}

const char* participant_standing(const IncomingRound& round) {
    if (round.participation != Participation::Rolled || round.value < 0 || round.leader.value < 0) return "";
    if (round.value == round.leader.value) {
        if (round.leader.tied) return "tied";
        if (same_character(round.leader.player, state.character)) return "leading";
        return "";
    }
    const bool behind = round.notice.order == WinnerOrder::High ? round.value < round.leader.value
                                                                : round.value > round.leader.value;
    return behind ? "behind" : "";
}

bool supports_pass(const IncomingRound& round) {
    return round.reference || round.notice.round_number || !round.notice.token.empty();
}

int incoming_snapshot(HailstoneOut* out, Time now, std::optional<std::int64_t> known) {
    tick_incoming(now);
    IncomingStamp stamp;
    stamp.changes = state.incoming_changes;
    stamp.ready = ready();
    stamp.chat = chat_allowed();
    const bool command = HAILSTONE_HOST_HAS(host, do_command);
    for (std::size_t i = 0; i < state.incoming.size(); ++i) {
        const auto& round = state.incoming[i];
        if (!round.open(now)) continue;
        stamp.timers[i] = round.deadline ? static_cast<int>(
            std::chrono::ceil<std::chrono::seconds>(*round.deadline - now).count()) : -1;
        if (stamp.ready && command && round.participation == Participation::Ready && range_is_shared(round, now)) {
            stamp.shared |= std::uint32_t{1} << i;
        }
    }
    Output output(out);
    if (!incoming_stamp || !(*incoming_stamp == stamp)) {
        incoming_content_revision = next_view_revision();
        incoming_stamp = stamp;
    }
    if (known && *known == incoming_content_revision) {
        output.boolean(nullptr, false);
        return 1;
    }
    output.table();
    output.integer("revision", static_cast<std::int64_t>(incoming_revision));
    output.integer("content_revision", incoming_content_revision);
    output.array("rounds");
    for (std::size_t i = 0; i < state.incoming.size(); ++i) {
        const auto& round = state.incoming[i];
        const auto& spec = round.notice.spec;
        const bool open = stamp.timers[i] != 0;
        const bool can_roll = open && stamp.ready && command &&
            round.participation == Participation::Ready;
        const bool shared = (stamp.shared & (std::uint32_t{1} << i)) != 0;
        const bool can_pass = open && stamp.ready && round.participation == Participation::Rolled &&
            supports_pass(round) && stamp.chat;
        const char* feedback = round.feedback.c_str();
        if (round.feedback.empty() && open) {
            if (!stamp.ready) feedback = "Waiting to enter a zone where Dicewatch is allowed.";
            else if (can_roll && shared) feedback = "Another open round uses this range. Roll is unavailable.";
            else if (round.participation == Participation::Rolled && !supports_pass(round))
                feedback = "Standings are local. This notice does not support Pass.";
            else if (round.participation == Participation::Rolled && !stamp.chat)
                feedback = "Pass needs Hailstone chat permission.";
        }
        output.table();
        output.integer("id", static_cast<std::int64_t>(round.id));
        output.string("label", spec.label);
        output.string("item_tag", spec.item ? spec.item->raw.substr(1, spec.item->raw.size() - 2) : std::string{});
        output.string("host", round.organizer);
        output.string("channel", channel_title(round.channel));
        output.string("round_number", round.notice.round_number ? std::to_string(round.notice.round_number) : std::string{});
        output.string("order", order_name(round.notice.order));
        output.integer("low", spec.range.low);
        output.integer("high", spec.range.high);
        output.integer("time_left", stamp.timers[i]);
        output.integer("value", round.value);
        output.integer("highest", round.leader.value);
        output.string("highest_player", round.leader.tied ? "Tie" :
            same_character(round.leader.player, state.character) ? "You" : round.leader.player);
        const bool organizer_result = (round.host_closed && !round.result_withheld) || !round.notice.token.empty();
        output.string("standings_source", organizer_result ? "organizer" : "nearby");
        output.string("standing", participant_standing(round));
        output.string("state", participation_name(round.participation));
        output.boolean("open", open);
        output.boolean("can_roll", can_roll && !shared);
        output.boolean("can_pass", can_pass);
        output.string("status", feedback);
        output.close();
    }
    output.close();
    output.close();
    return 1;
}

AnnouncementPreviews make_previews() {
    Round sample;
    sample.spec = {{200, 1000}, "Band of Echoes", {}};
    sample.settings = state.preferences.defaults;
    if (sample.settings.duration_seconds > 0) sample.deadline = Time{} + std::chrono::seconds(sample.settings.duration_seconds);
    auto start = opening_announcement(sample).plain;
    sample.settings.order = WinnerOrder::High;
    sample.deadline.reset();
    sample.ended_at = Time{};
    sample.end_reason = EndReason::Manual;
    sample.rolls = {{"Trust", 921, {}, RollStatus::Counted}, {"Wren", 803, {}, RollStatus::Counted}};
    auto award = award_announcement(LedgerEntry{{}, {}, 0, std::move(sample), "Wren"}).plain;
    return {state.preferences.defaults, std::move(start), std::move(award)};
}

void emit_announcements(Output& output, bool can_chat, bool clipboard, const AnnouncementPreviews* previews) {
    const auto& settings = state.preferences.announcements;
    output.table("announcements");
    output.string("start_mode", announcement_mode_name(settings.start_mode));
    output.string("start_channel", announcement_channel_name(settings.start_channel));
    output.string("award_mode", announcement_mode_name(settings.award_mode));
    output.string("award_channel", announcement_channel_name(settings.award_channel));
    output.boolean("announce_winner", settings.announce_winner);
    output.boolean("announce_countdown", settings.announce_countdown);
    output.boolean("chat_allowed", can_chat);
    if (previews) {
        output.boolean("clipboard_available", clipboard);
        output.string("start_preview", previews->start);
        output.string("award_preview", previews->award);
    }
    output.close();

    if (state.announcement) {
        const auto& notice = *state.announcement;
        output.table("announcement");
        output.string("event", notice.event == AnnouncementEvent::Opened ? "start" : "award");
        output.string("kind", notice.kind == NoticeKind::Submitted ? "sent" : notice.kind == NoticeKind::Copied ? "copy" : "blocked");
        output.string("message", notice.message);
        output.string("status", notice.status);
        output.integer("revision", static_cast<std::int64_t>(notice.revision));
        output.close();
    }
}

void emit_round_fields(Output& output, const Round& round, Time now, std::size_t counted,
                       const std::string& leader, const LedgerEntry* receipt) {
    output.integer("id", static_cast<std::int64_t>(round.id));
    output.string("label", round.spec.label);
    output.integer("low", round.spec.range.low);
    output.integer("high", round.spec.range.high);
    output.string("order", order_name(round.settings.order));
    output.boolean("closed", !round.open());
    output.string("status", status(round));
    output.integer("total", static_cast<std::int64_t>(round.rolls.size()));
    output.integer("counted", static_cast<std::int64_t>(counted));
    output.integer("dropped", static_cast<std::int64_t>(round.dropped_rolls));
    output.integer("remaining", round.remaining_seconds(now).value_or(-1));
    output.string("leader", leader);
    output.boolean("linked", round.spec.item.has_value());
    if (receipt) {
        output.string("key", receipt->key);
        output.string("session", receipt->session);
        output.string("date", local_date(receipt->ended_unix));
        output.string("recipient", receipt->recipient);
    }
}

void emit_ranking(Output& output, const std::vector<Standing>& standings, std::size_t first, std::size_t count) {
    output.array("ranked");
    for (auto i = first; i < std::min(first + count, standings.size()); ++i) {
        const auto& entry = standings[i];
        output.table();
        output.integer("rank", static_cast<std::int64_t>(entry.rank));
        output.string("player", entry.player);
        output.integer("value", entry.value);
        output.close();
    }
    output.close();
}

void emit_roll_log(Output& output, const Round& round, std::size_t first, std::size_t count) {
    output.array("log");
    for (auto i = first; i < std::min(first + count, round.rolls.size()); ++i) {
        const auto& entry = round.rolls[round.rolls.size() - i - 1];
        output.table();
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(entry.received_at - round.started_at);
        output.integer("time", std::max<std::int64_t>(0, elapsed.count()));
        output.string("player", entry.player);
        output.integer("value", entry.value);
        output.string("status", roll_status(entry.status));
        output.close();
    }
    output.close();
}

void emit_round(Output& output, const Round& round, Time now, bool detail, bool summary,
                const char* key = nullptr, const LedgerEntry* receipt = nullptr) {
    const auto standings = round.standings();
    const auto leader = leading_text(round, standings);
    output.table(key);
    emit_round_fields(output, round, now, standings.size(), leader, receipt);
    if (summary && !round.open()) output.string("summary", summarize(round, standings, leader));
    if (detail) {
        emit_ranking(output, standings, 0, standings.size());
        emit_roll_log(output, round, 0, round.rolls.size());
    }
    output.close();
}

void emit_main_fields(Output& output, bool permitted) {
    output.boolean("ready", permitted);
    output.string("message", state.message);
    output.boolean("error", state.error);
    output.string("view", view_name(state.preferences.view));
    output.boolean("mini", state.preferences.mini);
    output.integer("selected", static_cast<std::int64_t>(state.selected));
    output.string("ledger_session", state.session);
    output.integer("ledger_revision", static_cast<std::int64_t>(state.ledger_revision));
    output.table("defaults");
    output.string("duplicate", duplicate_name(state.preferences.defaults.duplicates));
    output.string("order", order_name(state.preferences.defaults.order));
    output.integer("duration", state.preferences.defaults.duration_seconds);
    output.boolean("record_late", state.preferences.record_late);
    output.close();
}

int panel_state(void*, const HailstoneArgs*, HailstoneOut* out) noexcept {
    try {
        Output output(out);
        const auto now = Clock::now();
        output.table();
        output.boolean("open", state.open);
        if (state.open) {
            emit_main_fields(output, ready());
            const auto previews = make_previews();
            emit_announcements(output, chat_allowed(), clipboard_available(), &previews);
            output.array("rounds");
            for (const auto& entry : state.tracker.rounds()) emit_round(output, entry, now, false, false);
            output.close();
            output.array("history");
            for (const auto& entry : state.tracker.history()) emit_round(output, entry, now, false, true);
            output.close();
            if (const auto* round = state.tracker.find(state.selected)) {
                const auto entry = round->open() ? state.ledger.end() : find_ledger(ledger_key(round->id));
                emit_round(output, *round, now, true, true, "current", entry == state.ledger.end() ? nullptr : &*entry);
            }
        }
        output.close();
        return 1;
    } catch (...) {
        return 0;
    }
}

std::optional<std::string_view> string_arg(const HailstoneArgs* args, std::size_t index, std::size_t max) {
    HailstoneValue value{};
    if (!host->arg(host->host, args, index, &value) || value.kind != HAILSTONE_STRING) return std::nullopt;
    return bounded_text(value.s, max);
}

int panel_ledger(void*, const HailstoneArgs* args, HailstoneOut* out) noexcept {
    try {
        Output output(out);
        output.table();
        output.string("current_session", state.session);
        const auto now = Clock::now();
        if (state.open && !state.session.empty()) sync_ledger(now);
        const auto draft = string_arg(args, 0, 64);
        const auto error = !state.ledger_write_error.empty() ? state.ledger_write_error : state.ledger_load_error;
        if (!error.empty()) output.string("error", error);
        output.array("entries");
        if (state.open) {
            for (const auto& entry : state.ledger) emit_round(output, entry.round, now, false, false, nullptr, &entry);
        }
        output.close();
        output.array("sessions");
        if (state.open && !state.session.empty()) {
            output.table();
            output.string("key", state.session);
            output.string("label", "This session");
            output.close();
            std::vector<std::string_view> sessions{state.session};
            for (const auto& entry : state.ledger) {
                if (std::find(sessions.begin(), sessions.end(), entry.session) != sessions.end()) continue;
                sessions.push_back(entry.session);
                output.table();
                output.string("key", entry.session);
                output.string("label", local_date(entry.ended_unix));
                output.close();
            }
        }
        output.close();
        if (state.open && draft) {
            const auto selected = find_ledger(*draft);
            if (selected != state.ledger.end()) emit_round(output, selected->round, now, true, true, "selected", &*selected);
        }
        output.close();
        return 1;
    } catch (...) {
        return 0;
    }
}

int panel_raid_summary(void*, const HailstoneArgs* args, HailstoneOut* out) noexcept {
    try {
        Output output(out);
        output.array(nullptr);
        const auto session = string_arg(args, 0, 32);
        if (state.open && !state.session.empty() && session && valid_ledger_session(*session)) {
            std::string label = "This session";
            if (*session != state.session) {
                const auto entry = std::find_if(state.ledger.begin(), state.ledger.end(), [&](const LedgerEntry& record) {
                    return record.session == *session;
                });
                label = entry == state.ledger.end() ? "Previous session" : local_date(entry->ended_unix);
            }
            for (const auto& page : make_raid_summary(label, state.ledger, *session)) output.string(nullptr, page);
        }
        output.close();
        return 1;
    } catch (...) {
        return 0;
    }
}

std::string record_award(const HailstoneArgs* args) {
    if (state.session.empty() || state.profile.empty()) return "The character's loot ledger is unavailable.";
    const auto key = string_arg(args, 1, 64);
    const auto name = string_arg(args, 2, max_player_bytes);
    if (!key || !name) return "Select a finished round and enter up to 64 bytes for the recipient.";
    auto recipient = *name;
    const auto first = recipient.find_first_not_of(" \t");
    recipient = first == std::string_view::npos ? std::string_view{} : recipient.substr(first, recipient.find_last_not_of(" \t") - first + 1);
    if (!valid_ledger_recipient(recipient)) return "Use a recipient name without control characters.";
    const auto entry = find_ledger(*key);
    if (entry == state.ledger.end()) return "This round is no longer in the loot ledger.";
    const auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    const bool changed = !std::equal(entry->recipient.begin(), entry->recipient.end(), recipient.begin(), recipient.end(),
                                    [&](char left, char right) { return fold(left) == fold(right); });
    if (entry->recipient == recipient &&
        std::find(state.pending_ledger.begin(), state.pending_ledger.end(), *key) == state.pending_ledger.end()) return {};
    auto updated = *entry;
    updated.recipient = recipient;
    const auto error = save_ledger_entry(state.profile, updated);
    if (!error.empty()) return error;
    entry->recipient = std::move(updated.recipient);
    state.pending_ledger.erase(std::remove(state.pending_ledger.begin(), state.pending_ledger.end(), *key), state.pending_ledger.end());
    if (state.pending_ledger.empty()) state.ledger_write_error.clear();
    ++state.ledger_revision;
    if (changed && !entry->recipient.empty() && entry->session == state.session && state.online) {
        announce(AnnouncementEvent::Awarded, award_announcement(*entry));
    }
    return {};
}

std::optional<std::int64_t> integer_arg(const HailstoneArgs* args, std::size_t index) {
    HailstoneValue value{};
    if (!host->arg(host->host, args, index, &value) || value.kind != HAILSTONE_INT) return std::nullopt;
    return value.i;
}

Panel view_panel(std::optional<std::string_view> name) {
    if (name == "new") return Panel::New;
    if (name == "settings") return Panel::Settings;
    if (name == "ledger") return Panel::Ledger;
    if (name == "discord") return Panel::Discord;
    if (name == "results") return Panel::Results;
    return Panel::Round;
}

CachedRanking& cached_ranking(const Round& round, std::size_t slot) {
    auto& cached = main_view.rankings[slot];
    const bool reordered = cached.id != round.id || cached.revision != round.ranking_revision;
    if (reordered) {
        auto standings = round.standings();
        auto leader = leading_text(round, standings);
        cached.standings = std::move(standings);
        cached.leader = std::move(leader);
        cached.id = round.id;
        cached.revision = round.ranking_revision;
        cached.open = round.open();
        cached.summary.reset();
    } else if (cached.open != round.open()) {
        cached.leader = leading_text(round, cached.standings);
        cached.open = round.open();
        cached.summary.reset();
    }
    return cached;
}

std::size_t page_number(std::int64_t requested, std::size_t rows) {
    const auto pages = std::max<std::size_t>(1, (rows + view_page_size - 1) / view_page_size);
    return static_cast<std::size_t>(std::clamp<std::int64_t>(requested, 1, static_cast<std::int64_t>(pages)));
}

int panel_view_flags(void*, const HailstoneArgs*, HailstoneOut* out) noexcept {
    try {
        Output output(out);
        output.integer(nullptr, (state.open ? 1 : 0) | (state.incoming.empty() ? 0 : 2));
        return 1;
    } catch (...) {
        return 0;
    }
}

int panel_view_state(void*, const HailstoneArgs* args, HailstoneOut* out) noexcept {
    try {
        const auto known = integer_arg(args, 0);
        const auto now = Clock::now();
        const auto& rounds = state.tracker.rounds();
        MainStamp stamp;
        stamp.open = state.open;
        if (stamp.open) {
            stamp.panel = view_panel(string_arg(args, 1, 8));
            stamp.ranked_page = std::clamp<std::int64_t>(integer_arg(args, 2).value_or(1), 1, max_rolls_per_round);
            stamp.log_page = std::clamp<std::int64_t>(integer_arg(args, 3).value_or(1), 1, max_rolls_per_round);
            stamp.tracker = state.tracker.revision();
            stamp.settings = state.view_changes;
            stamp.ledger = state.ledger_revision;
            stamp.ready = ready();
            stamp.chat = chat_allowed();
            for (std::size_t i = 0; i < rounds.size(); ++i) {
                stamp.timers[i] = rounds[i].remaining_seconds(now).value_or(-1);
            }
            if (stamp.panel == Panel::Settings) {
                if (!main_view.stamp || !main_view.stamp->open || main_view.stamp->panel != Panel::Settings ||
                    now >= main_view.next_clipboard_probe) {
                    main_view.clipboard = clipboard_available();
                    main_view.next_clipboard_probe = now + std::chrono::milliseconds(100);
                }
                stamp.clipboard = main_view.clipboard;
            }
        }
        if (!main_view.stamp || !(*main_view.stamp == stamp)) {
            main_view.stamp = stamp;
            main_view.revision = next_view_revision();
        }
        Output output(out);
        if (known && *known == main_view.revision) {
            output.boolean(nullptr, false);
            return 1;
        }

        output.table();
        output.boolean("open", stamp.open);
        output.integer("revision", main_view.revision);
        if (stamp.open) {
            emit_main_fields(output, stamp.ready);
            const AnnouncementPreviews* previews = nullptr;
            if (stamp.panel == Panel::Settings) {
                const auto& defaults = state.preferences.defaults;
                const auto matches = [&](const Settings& cached) {
                    return std::tie(cached.duplicates, cached.order, cached.duration_seconds) ==
                        std::tie(defaults.duplicates, defaults.order, defaults.duration_seconds);
                };
                if (!main_view.previews || !matches(main_view.previews->defaults)) main_view.previews = make_previews();
                previews = &*main_view.previews;
            }
            emit_announcements(output, stamp.chat, stamp.clipboard, previews);
            output.array("rounds");
            for (std::size_t i = 0; i < rounds.size(); ++i) {
                const auto& round = rounds[i];
                const auto& cached = cached_ranking(round, i);
                output.table();
                emit_round_fields(output, round, now, cached.standings.size(), cached.leader, nullptr);
                output.close();
            }
            output.close();
            if (const auto* round = state.tracker.find(state.selected)) {
                auto& cached = cached_ranking(*round, static_cast<std::size_t>(round - rounds.data()));
                const auto entry = round->open() ? state.ledger.end() : find_ledger(ledger_key(round->id));
                const auto ranked_page = page_number(stamp.ranked_page, cached.standings.size());
                const auto log_page = page_number(stamp.log_page, round->rolls.size());
                output.table("current");
                emit_round_fields(output, *round, now, cached.standings.size(), cached.leader,
                                  entry == state.ledger.end() ? nullptr : &*entry);
                output.integer("ranked_total", static_cast<std::int64_t>(cached.standings.size()));
                output.integer("log_total", static_cast<std::int64_t>(round->rolls.size()));
                output.integer("ranked_page", static_cast<std::int64_t>(ranked_page));
                output.integer("log_page", static_cast<std::int64_t>(log_page));
                if (!cached.standings.empty()) output.integer("leader_value", cached.standings.front().value);
                if (!round->open() && (stamp.panel == Panel::Round || stamp.panel == Panel::Results)) {
                    if (!cached.summary) cached.summary = summarize(*round, cached.standings, cached.leader);
                    output.string("summary", *cached.summary);
                }
                if (stamp.panel == Panel::Round && !state.preferences.mini) {
                    if (state.preferences.view != View::Log)
                        emit_ranking(output, cached.standings, (ranked_page - 1) * view_page_size, view_page_size);
                    if (state.preferences.view != View::Ranked)
                        emit_roll_log(output, *round, (log_page - 1) * view_page_size, view_page_size);
                }
                output.close();
            }
        }
        output.close();
        return 1;
    } catch (...) {
        return 0;
    }
}

int participant_action(const HailstoneArgs* args, HailstoneOut* out, bool pass, Time now) {
    tick_incoming(now);
    const auto id = integer_arg(args, 1);
    if (!id || *id <= 0 || !ready() || !HAILSTONE_HOST_HAS(host, do_command)) {
        return action_reply(out, false, "Enter a zone where Dicewatch can run commands.");
    }
    auto round = std::find_if(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& row) {
        return row.id == static_cast<RoundId>(*id);
    });
    if (round == state.incoming.end() || !round->open(now)) return action_reply(out, false, "That round has closed.");

    std::string command;
    if (pass) {
        if (round->participation != Participation::Rolled) return action_reply(out, false, "There is no roll to pass on.");
        if (!supports_pass(*round)) return action_reply(out, false, "This notice does not support Pass.");
        if (!chat_allowed()) return action_reply(out, false, "Pass needs Hailstone chat permission.");
        std::optional<std::string> tell;
        if (round->reference) {
            tell = round_tell(round->organizer, referenced_notice_text(
                {RoundNoticeKind::PassRequest, *round->reference, -1, -1, {}, false, round->value}));
        } else if (round->notice.round_number) {
            tell = round_tell(round->organizer, round_notice_text({RoundNoticeKind::PassRequest, round->notice.round_number}));
        } else {
            tell = incoming_pass_command(round->organizer, {round->notice.token, IncomingPassKind::Request});
        }
        if (!tell) return action_reply(out, false, "Dicewatch could not address the organizer.");
        command = std::move(*tell);
        round->participation = Participation::Passing;
        round->pass_requested = true;
        round->requested_value = round->value;
    } else {
        if (round->participation != Participation::Ready) return action_reply(out, false, "You already rolled for this item.");
        if (range_is_shared(*round, now)) return action_reply(out, false, "Another open round uses this range.");
        const auto range = round->notice.spec.range;
        command = "/random ";
        if (range.low != 0) command += std::to_string(range.low) + ' ';
        command += std::to_string(range.high);
        round->participation = Participation::Rolling;
    }
    round->feedback.clear();
    round->waiting_until = now + reply_wait;
    ++state.incoming_changes;
    host->do_command(host->host, command.c_str());
    return action_reply(out, true, {});
}

std::optional<bool> boolean_arg(const HailstoneArgs* args, std::size_t index) {
    HailstoneValue value{};
    if (!host->arg(host->host, args, index, &value) || value.kind != HAILSTONE_BOOL) return std::nullopt;
    return value.i != 0;
}

std::optional<Settings> settings_args(const HailstoneArgs* args, std::size_t offset) {
    const auto duplicate = string_arg(args, offset, 8);
    const auto order = string_arg(args, offset + 1, 8);
    const auto duration = integer_arg(args, offset + 2);
    return duplicate && order && duration ? read_defaults(*duplicate, *order, *duration) : std::nullopt;
}

void start_round(std::string_view input, Settings settings, bool from_chat) {
    auto parsed = parse_itemroll(input);
    if (!parsed.spec) {
        note(std::move(parsed.error), true);
    } else {
        const auto range = parsed.spec->range;
        const auto now = Clock::now();
        const auto result = state.tracker.start(std::move(*parsed.spec), settings, now);
        sync_ledger(now);
        if (result.id) {
            state.selected = result.id;
            note("Opened " + range_label(range) + " for rolls.");
            if (const auto* round = state.tracker.find(result.id)) {
                announce(AnnouncementEvent::Opened, opening_announcement(*round), round);
            }
        } else {
            note(result.error, true);
        }
    }
    if (from_chat) say(state.message);
}

int panel_action(void*, const HailstoneArgs* args, HailstoneOut* out) noexcept {
    try {
        const auto action = string_arg(args, 0, 24);
        if (!action) return 0;
        if (*action == "incoming") return incoming_snapshot(out, Clock::now(), integer_arg(args, 1));
        if (*action == "incoming_roll" || *action == "incoming_pass") {
            return participant_action(args, out, *action == "incoming_pass", Clock::now());
        }
        if (*action == "hide") {
            state.open = false;
            return 0;
        }
        if (!state.open) return 0;
        ++state.view_changes;
        if (*action == "announcements") {
            const auto start_mode = string_arg(args, 1, 8);
            const auto start_channel = string_arg(args, 2, 8);
            const auto award_mode = string_arg(args, 3, 8);
            const auto award_channel = string_arg(args, 4, 8);
            auto settings = start_mode && start_channel && award_mode && award_channel
                ? read_announcements(*start_mode, *start_channel, *award_mode, *award_channel) : std::nullopt;
            if (!settings) return action_reply(out, false, "Choose valid announcement modes and channels.");
            const auto& previous = state.preferences.announcements;
            settings->announce_winner = boolean_arg(args, 5).value_or(previous.announce_winner);
            settings->announce_countdown = boolean_arg(args, 6).value_or(previous.announce_countdown);
            if ((settings->announce_winner && !previous.announce_winner) ||
                (settings->announce_countdown && !previous.announce_countdown)) {
                const auto now = Clock::now();
                state.tracker.tick(now);
                sync_ledger(now);
                if (settings->announce_countdown && !previous.announce_countdown) {
                    for (auto& hosted : state.hosted) {
                        if (const auto* round = state.tracker.find(hosted.id)) {
                            hosted.last_announced = round->remaining_seconds(now).value_or(-1);
                        }
                    }
                }
            }
            state.preferences.announcements = *settings;
            return action_reply(out, true, save_preferences() ? "Announcement settings saved."
                : "Announcement settings saved for this session.");
        }
        if (*action == "announcement_dismiss") {
            const auto revision = integer_arg(args, 1);
            if (state.announcement && revision && *revision > 0 &&
                static_cast<std::uint64_t>(*revision) == state.announcement->revision) state.announcement.reset();
            return 0;
        }
        if (*action == "announcement_copy") {
            if (!state.announcement) return action_reply(out, false, "There is no announcement to copy.");
            const auto revision = integer_arg(args, 1);
            if (!revision || *revision <= 0 || static_cast<std::uint64_t>(*revision) != state.announcement->revision) {
                return action_reply(out, false, "The announcement changed. Review the new text before copying.");
            }
            if (!write_clipboard(state.announcement->message)) {
                return action_reply(out, false, "The clipboard is unavailable. Select the text and use Copy.");
            }
            state.announcement->kind = NoticeKind::Copied;
            state.announcement->status = "Announcement copied to the clipboard.";
            state.announcement->revision = ++state.announcement_revision;
            return action_reply(out, true, state.announcement->status);
        }
        if (*action == "award") {
            const auto error = record_award(args);
            return action_reply(out, error.empty(), error.empty() ? "Updated loot recipient." : error);
        }
        if (*action == "layout") {
            const auto view_text = string_arg(args, 1, 8);
            const auto layout = view_text ? read_view(*view_text) : std::nullopt;
            const auto mini = boolean_arg(args, 2);
            if (layout && mini) {
                state.preferences.view = *layout;
                state.preferences.mini = *mini;
                if (!save_preferences()) note("Layout updated for this session.", false);
            }
            return 0;
        }

        if (!ready()) {
            note("Enter a zone where Dicewatch is permitted to track rolls.", true);
            return 0;
        }
        if (*action == "defaults") {
            const auto settings = settings_args(args, 1);
            if (!settings) note("Invalid round defaults.", true);
            else {
                state.preferences.defaults = *settings;
                state.preferences.record_late = boolean_arg(args, 4).value_or(state.preferences.record_late);
                if (save_preferences()) note("Saved round defaults.");
                else note("Defaults updated for this session.");
            }
            return 0;
        }
        if (*action == "start") {
            const auto range = string_arg(args, 1, 16);
            const auto label = string_arg(args, 2, max_label_bytes);
            const auto settings = settings_args(args, 3);
            if (!range || !label || !settings) note("Enter a valid range, round name, and settings.", true);
            else {
                std::string input(*range);
                input += ' ';
                input += label->empty() ? std::string_view("Loot roll") : *label;
                start_round(input, *settings, false);
            }
            return 0;
        }

        const auto value = integer_arg(args, 1);
        if (!value || *value <= 0) return 0;
        const auto id = static_cast<RoundId>(*value);
        if (*action == "select") {
            if (state.tracker.find(id)) state.selected = id;
        } else if (*action == "end") {
            const auto now = Clock::now();
            if (id != state.selected || !state.tracker.end(id, now)) note("This round is already closed or no longer selected.", true);
            else note("Round ended.");
            sync_ledger(now);
        } else if (*action == "timer") {
            const auto seconds = integer_arg(args, 2);
            if (id != state.selected || !seconds || *seconds < 0 || *seconds > max_duration_seconds ||
                !state.tracker.set_timer(id, static_cast<int>(*seconds), Clock::now())) {
                note("Select an open round and enter a valid timer.", true);
            } else {
                note(*seconds == 0 ? "Auto end is off for this round." : "Auto end is set for this round.");
                for (auto& round : state.hosted) if (round.id == id) round.timer_changed = true;
            }
        }
    } catch (...) {}
    return 0;
}

void itemroll_command(void*, const char* args) noexcept {
    try {
        if (!ready()) refresh_character();
        if (!ready()) {
            say("Enter a zone where Dicewatch is permitted to track rolls.");
            return;
        }
        const auto input = bounded_text(args, command_size);
        if (!input) {
            say("The itemroll command was too long.");
            return;
        }
        state.open = true;
        start_round(*input, state.preferences.defaults, true);
    } catch (...) {}
}

void show_command(void*, const char* args) noexcept {
    try {
        const auto input = bounded_text(args, 16);
        if (!input || (!input->empty() && *input != "show" && *input != "hide")) {
            say("Use /dicewatch to open the tracker, or /dicewatch hide to close it.");
            return;
        }
        state.open = *input != "hide";
    } catch (...) {}
}

void unregister() {
    if (view_registered) host->remove_ui_function(host->host, "view_state");
    if (flags_registered) host->remove_ui_function(host->host, "view_flags");
    if (report_registered) host->remove_ui_function(host->host, "raid_summary");
    if (ledger_registered) host->remove_ui_function(host->host, "ledger");
    if (action_registered) host->remove_ui_function(host->host, "action");
    if (model_registered) host->remove_ui_function(host->host, "state");
    if (roll_command_registered) host->remove_command(host->host, "/itemroll");
    if (panel_command_registered) host->remove_command(host->host, "/dicewatch");
    if (dice_command_registered) host->remove_command(host->host, "/dice");
    dice_command_registered = false;
    flags_registered = view_registered = false;
    report_registered = ledger_registered = action_registered = model_registered = roll_command_registered = panel_command_registered = false;
}

std::uint32_t read_le32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) |
        (static_cast<std::uint32_t>(data[2]) << 16) | (static_cast<std::uint32_t>(data[3]) << 24);
}
} // namespace

HAILSTONE_API void InitializePlugin() noexcept {
    try {
        if (!HAILSTONE_HOST_HAS(host, caps) || !HAILSTONE_HOST_HAS(host, get_player) ||
            !HAILSTONE_HOST_HAS(host, add_command) || !HAILSTONE_HOST_HAS(host, remove_command) ||
            !HAILSTONE_HOST_HAS(host, add_ui_function) || !HAILSTONE_HOST_HAS(host, remove_ui_function) ||
            !HAILSTONE_HOST_HAS(host, arg) || !HAILSTONE_HOST_HAS(host, out_begin_table) ||
            !HAILSTONE_HOST_HAS(host, out_begin_array) || !HAILSTONE_HOST_HAS(host, out_key) ||
            !HAILSTONE_HOST_HAS(host, out_end) || !HAILSTONE_HOST_HAS(host, out_value)) return;
        panel_command_registered = host->add_command(host->host, "/dicewatch", show_command, nullptr) != 0;
        roll_command_registered = host->add_command(host->host, "/itemroll", itemroll_command, nullptr) != 0;
        model_registered = host->add_ui_function(host->host, "state", panel_state, nullptr) != 0;
        action_registered = host->add_ui_function(host->host, "action", panel_action, nullptr) != 0;
        ledger_registered = host->add_ui_function(host->host, "ledger", panel_ledger, nullptr) != 0;
        report_registered = host->add_ui_function(host->host, "raid_summary", panel_raid_summary, nullptr) != 0;
        if (!(panel_command_registered && roll_command_registered && model_registered && action_registered &&
              ledger_registered && report_registered)) {
            unregister();
            if (HAILSTONE_HOST_HAS(host, log)) host->log(host->host, 2, "Dicewatch commands or UI were unavailable.");
            return;
        }
        flags_registered = host->add_ui_function(host->host, "view_flags", panel_view_flags, nullptr) != 0;
        if (flags_registered) {
            view_registered = host->add_ui_function(host->host, "view_state", panel_view_state, nullptr) != 0;
            if (!view_registered) {
                host->remove_ui_function(host->host, "view_flags");
                flags_registered = false;
            }
        }
        dice_command_registered = host->add_command(host->host, "/dice", show_command, nullptr) != 0;
        state.initialized = true;
        if (HAILSTONE_HOST_HAS(host, add_menu)) host->add_menu(host->host, "Dicewatch", "/dicewatch");
        refresh_character();
    } catch (...) {
        unregister();
        state.initialized = false;
    }
}

HAILSTONE_API void ShutdownPlugin() noexcept {
    try {
        unregister();
        leave_game();
        state.initialized = false;
    } catch (...) {}
}

HAILSTONE_API void SetGameState(int game_state) noexcept {
    try {
        if (!state.initialized) return;
        if (game_state == GAMESTATE_INGAME) refresh_character();
        else leave_game();
    } catch (...) {
        state.online = false;
    }
}

HAILSTONE_API void OnBeginZone() noexcept {
    state.zoning = true;
    state.online = false;
}

HAILSTONE_API void OnZoned() noexcept {
    try {
        state.zoning = false;
        if (state.initialized) refresh_character();
    } catch (...) {
        state.online = false;
    }
}

HAILSTONE_API void OnPulse() noexcept {
    try {
        if (!state.initialized) return;
        const auto now = Clock::now();
        state.tracker.tick(now);
        tick_incoming(now);
        sync_ledger(now);
        if (!state.online && !state.zoning && now >= state.refresh_at) {
            refresh_character();
            state.refresh_at = now + std::chrono::seconds(1);
        }
        flush_notices(now);
    } catch (...) {}
}

HAILSTONE_API int OnPacket(int stream, int direction, HailstonePacket* packet) noexcept {
    try {
        if (stream != HAILSTONE_STREAM_ZONE || direction != HAILSTONE_IN || !packet || !packet->data ||
            (packet->opcode != random_reply_opcode && packet->opcode != channel_message_opcode) || !ready()) return 0;
        const auto now = Clock::now();
        if (packet->opcode == channel_message_opcode) {
            if (const auto message = decode_channel_message(packet->data, packet->size)) receive_chat(*message, now);
            return 0;
        }
        if (packet->size != random_reply_size) return 0;
        const std::uint8_t* const data = packet->data;
        const auto low = read_le32(data);
        const auto high = read_le32(data + 4);
        const auto value = read_le32(data + 8);
        if (low > high || high > max_roll_value || value < low || value > high) return 0;

        const auto* const name = reinterpret_cast<const char*>(data + 12);
        const auto* const end = std::find(name, name + 64, '\0');
        if (end == name || end == name + 64) return 0;
        const std::string_view player(name, static_cast<std::size_t>(end - name));
        const Range range{static_cast<int>(low), static_cast<int>(high)};
        // Server replies carry bounds but no item. A new incoming round owns its range, even
        // while a previous local round would still accept late log entries.
        const bool record_late = state.preferences.record_late &&
            std::none_of(state.incoming.begin(), state.incoming.end(), [&](const IncomingRound& round) {
                const bool pending = round.participation == Participation::Rolling && now < round.waiting_until;
                return round.notice.spec.range == range && (round.open(now) || pending);
            });
        (void)state.tracker.ingest(player, range, static_cast<int>(value), now, record_late);
        receive_roll(player, range, static_cast<int>(value), now);
    } catch (...) {}
    return 0;
}
