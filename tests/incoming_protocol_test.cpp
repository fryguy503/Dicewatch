#include "incoming_protocol.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace dicewatch;

constexpr const char* token = "37ec069a4e4fb772";
constexpr const char* long_token = "37ec069a4e4fb77212345678";

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) throw std::runtime_error("Line " + std::to_string(__LINE__) + ": " #__VA_ARGS__); \
} while (false)

std::vector<std::uint8_t> packet(std::string_view sender, std::string_view target, std::uint32_t channel,
                                 std::string_view text, std::size_t trailer = 15) {
    std::vector<std::uint8_t> result;
    const auto append_cstring = [&](std::string_view value) {
        result.insert(result.end(), value.begin(), value.end());
        result.push_back(0);
    };
    append_cstring(sender);
    append_cstring(target);
    const auto header = result.size();
    result.resize(result.size() + 21);
    for (unsigned n = 0; n < 4; ++n) result[header + 8 + n] = static_cast<std::uint8_t>(channel >> (8 * n));
    append_cstring(text);
    result.resize(result.size() + trailer);
    return result;
}

void packets() {
    const auto say = packet("Trust", "", 8, "Loot roll");
    const auto decoded = decode_channel_message(say.data(), say.size());
    CHECK(decoded && decoded->sender == "Trust" && decoded->target.empty() && decoded->body == "Loot roll");
    CHECK(decoded->channel == 8 && notice_channel(decoded->channel) == AnnouncementChannel::Say);
    CHECK(notice_channel(0) == AnnouncementChannel::Guild);
    CHECK(notice_channel(2) == AnnouncementChannel::Group);
    CHECK(notice_channel(15) == AnnouncementChannel::Raid);
    CHECK(!notice_channel(tell_channel) && !notice_channel(14));

    const auto tell = packet("Wren", "Trust", tell_channel, "Dicewatch pass", 0);
    const auto direct = decode_channel_message(tell.data(), tell.size());
    CHECK(direct && direct->sender == "Wren" && direct->target == "Trust" && direct->channel == tell_channel);
    CHECK(!decode_channel_message(tell.data(), tell.size() - 1));
    CHECK(!decode_channel_message(nullptr, tell.size()));
    for (std::size_t length = 0; length < tell.size(); ++length) {
        CHECK(!decode_channel_message(tell.data(), length));
    }
    for (const auto& invalid : {packet("Trust Person", "", 8, "Loot roll"),
                                packet("Trust", std::string(64, 'T'), 8, "Loot roll"),
                                packet("Trust", "", 8, ""),
                                packet("Trust", "", 8, "Loot roll", 16),
                                packet("Trust", "", 8, std::string(2048, 'A'), 0)}) {
        CHECK(!decode_channel_message(invalid.data(), invalid.size()));
    }
}

void openings() {
    const auto legacy = parse_incoming_opening("Loot roll open for Crown of Dawn. Use /random 500. Highest roll wins.");
    CHECK(legacy && legacy->token.empty() && !legacy->spec.item);
    CHECK(legacy->spec.range == Range{0, 500} && legacy->order == WinnerOrder::High && legacy->duration_seconds == 0);

    const auto tag = std::string(1, item_link_delimiter) + "0000F4241" + std::string(60, '0') + "114ACFDB" +
        "Hero. Use /random 1000" + item_link_delimiter;
    const auto item = parse_item_link(tag);
    CHECK(item && item->id == 1000001);
    Tracker tracker;
    const auto result = tracker.start({{200, 1000}, item->label, item}, {DuplicatePolicy::First, WinnerOrder::Low, 1},
                                      Time{});
    CHECK(result.id);
    const auto announce = incoming_opening_announcement(*tracker.find(result.id), token);
    CHECK(chat_command(AnnouncementChannel::Raid, announce.with_item_link));
    const auto parsed = parse_incoming_opening(announce.with_item_link);
    CHECK(parsed && parsed->token == token && parsed->spec.item && parsed->spec.item->raw == tag);
    CHECK(parsed->spec.range == Range{200, 1000} && parsed->order == WinnerOrder::Low && parsed->duration_seconds == 1);
    CHECK(parsed->spec.label == "Hero. Use /random 1000");

    const auto fallback = parse_incoming_opening(announce.plain);
    CHECK(fallback && fallback->token == token && !fallback->spec.item && fallback->duration_seconds == 1);
    CHECK(incoming_opening_announcement(*tracker.find(result.id), "bogus").plain.empty());

    const std::string valid = "Loot roll open for Crown. Use /random 500. Highest roll wins.";
    CHECK(parse_incoming_opening(valid + " Ends in 3600 seconds. [DW1 " + long_token + ']'));
    for (const auto* suffix : {" Now rolling!", " Ends in 0 seconds.", " Ends in 3601 seconds.", " Ends in 1 seconds.",
                               " [DW1 37ec069a4e4fb772 ]", " [DW1 37eC069a4e4fb772]", " [DW2 37ec069a4e4fb772]"}) {
        CHECK(!parse_incoming_opening(valid + suffix));
    }
    for (const auto* cmd : {"5000 1000", "0", "-1 500", "32001", "500 /say", "500 ", "500  1000"}) {
        CHECK(!parse_incoming_opening(std::string("Loot roll open for Crown. Use /random ") + cmd +
                                      ". Highest roll wins."));
    }
}

void numbered_openings() {
    const auto tag = std::string(1, item_link_delimiter) + "0000F4241" + std::string(60, '0') + "114ACFDB" +
        "Primordial Substance" + item_link_delimiter;
    const auto item = parse_item_link(tag);
    CHECK(item);
    Tracker tracker;
    const auto started = tracker.start({{0, 1100}, item->label, item}, {DuplicatePolicy::Last, WinnerOrder::High, 60}, Time{});
    CHECK(started.id);
    const auto& round = *tracker.find(started.id);
    const auto opening = numbered_opening_announcement(round, 42);
    CHECK(opening.plain == "Loot roll open for Primordial Substance. Use /random 1100. Highest roll wins. "
                            "Ends in 60 seconds. Dicewatch round 42. Last roll per player counts.");
    CHECK(chat_command(AnnouncementChannel::Group, opening.with_item_link));
    const auto decoded = parse_incoming_opening(opening.with_item_link);
    CHECK(decoded && decoded->token.empty() && decoded->round_number == 42 && decoded->duplicates == DuplicatePolicy::Last);
    CHECK(decoded->duration_seconds == 60 && decoded->spec.item && decoded->spec.item->raw == tag);
    CHECK(decoded->spec.range == Range{0, 1100} && decoded->order == WinnerOrder::High);
    CHECK(numbered_opening_announcement(round, 0).plain.empty());

    const std::string plain = "Loot roll open for Crown. Use /random 200 500. Lowest roll wins. Dicewatch round ";
    const auto first = parse_incoming_opening(plain + "1. First roll per player counts.");
    CHECK(first && first->round_number == 1 && first->duplicates == DuplicatePolicy::First &&
          first->duration_seconds == 0 && first->order == WinnerOrder::Low && first->spec.range == Range{200, 500});
    const auto best = parse_incoming_opening(plain + "18446744073709551615. Best roll per player counts.");
    CHECK(best && best->round_number == std::numeric_limits<std::uint64_t>::max() && best->duplicates == DuplicatePolicy::Best);

    for (const auto* suffix : {"0. First roll per player counts.", "01. First roll per player counts.",
                               "18446744073709551616. First roll per player counts.", "-1. First roll per player counts.",
                               "1. Each roll counts.", "1. First roll per player counts. ", "1.  Best roll per player counts.",
                               "1. First roll per player counts. [DW1 37ec069a4e4fb772]"}) {
        CHECK(!parse_incoming_opening(plain + suffix));
    }
}

void numbered_notices() {
    const auto check = [](const RoundNotice& notice, std::string_view expected) {
        const auto body = round_notice_text(notice);
        CHECK(body && *body == expected && chat_command(AnnouncementChannel::Raid, *body));
        const auto decoded = parse_round_notice(*body);
        CHECK(decoded && decoded->kind == notice.kind && decoded->round_number == notice.round_number &&
              decoded->seconds == notice.seconds && decoded->leader_value == notice.leader_value &&
              decoded->player == notice.player && decoded->tied == notice.tied);
    };
    check({RoundNoticeKind::Timer, 42, 1}, "Dicewatch round 42 now ends in 1 second.");
    check({RoundNoticeKind::Timer, 42, 3600}, "Dicewatch round 42 now ends in 3600 seconds.");
    check({RoundNoticeKind::Timer, 42}, "Dicewatch round 42 now has no time limit.");
    check({RoundNoticeKind::Closed, 42}, "Dicewatch round 42 is closed. No eligible rolls.");
    check({RoundNoticeKind::Closed, 42, -1, 734, "Wren"}, "Dicewatch round 42 is closed. Roll winner Wren (734).");
    check({RoundNoticeKind::Closed, 42, -1, 0, {}, true}, "Dicewatch round 42 is closed. Roll tie at 0.");
    check({RoundNoticeKind::Closed, 42, -1, 32000}, "Dicewatch round 42 is closed. Winning roll was 32000.");
    check({RoundNoticeKind::Withdrawn, 42, -1, -1, "Wren"}, "Wren withdrew from Dicewatch round 42.");
    check({RoundNoticeKind::Withdrawn, 42, -1, -1, "Dicewatch"}, "Dicewatch withdrew from Dicewatch round 42.");
    check({RoundNoticeKind::PassRequest, 42}, "Please withdraw my roll for Dicewatch round 42.");
    check({RoundNoticeKind::PassDenied, 42}, "Your roll for Dicewatch round 42 could not be withdrawn.");

    CHECK(!round_notice_text({RoundNoticeKind::Timer, 0, 60}));
    CHECK(!round_notice_text({RoundNoticeKind::Timer, 42, 0}));
    CHECK(!round_notice_text({RoundNoticeKind::Timer, 42, 3601}));
    CHECK(!round_notice_text({RoundNoticeKind::Closed, 42, -1, 32001}));
    CHECK(!round_notice_text({RoundNoticeKind::Closed, 42, -1, 10, "N;ame"}));
    CHECK(!round_notice_text({RoundNoticeKind::Withdrawn, 42, -1, -1, "N\name"}));
    for (const auto* invalid : {"Dicewatch round 042 now ends in 5 seconds.", "Dicewatch round 42 now ends in 05 seconds.",
                                "Dicewatch round 42 now ends in 1 seconds.", "Dicewatch round 42 now ends in  5 seconds.",
                                "Dicewatch round 18446744073709551616 now has no time limit.",
                                "Dicewatch round 42 is closed. Roll winner Wren (32001).",
                                "Dicewatch round 42 is closed. Roll winner Wren Extra (734).",
                                "Dicewatch round 42 is closed. Roll tie at -0.",
                                "Dicewatch round 42 is closed. No eligible rolls.\r", "Wrong name withdrew from Dicewatch round 42.",
                                "Wren withdrew from Dicewatch round 42. extra", "Please withdraw my roll for Dicewatch round 0.",
                                "Your roll for Dicewatch round 42 could not be withdrawn." "\t"}) {
        CHECK(!parse_round_notice(invalid));
    }
    CHECK(!parse_round_notice(std::string(max_announcement_bytes + 1, 'a')));
}

void referenced_openings() {
    const auto tag = std::string(1, item_link_delimiter) + "0000F4241" + std::string(60, '0') + "114ACFDB" +
        "Primordial Substance" + item_link_delimiter;
    const auto item = parse_item_link(tag);
    CHECK(item);
    Tracker tracker;
    const auto started = tracker.start({{0, 1100}, item->label, item}, {DuplicatePolicy::First, WinnerOrder::High, 60}, Time{});
    CHECK(started.id);
    const auto& round = *tracker.find(started.id);
    const auto text = referenced_opening_announcement(round);
    CHECK(text.plain == "Loot roll open for Primordial Substance. Use /random 1100. Highest roll wins. "
                          "Ends in 60 seconds. First roll per player counts.");
    CHECK(chat_command(AnnouncementChannel::Group, text.with_item_link));
    const auto opened = parse_incoming_opening(text.with_item_link);
    CHECK(opened && opened->referenced && opened->token.empty() && opened->round_number == 0 && opened->spec.item);
    CHECK(opened->spec.item->raw == tag && opened->duplicates == DuplicatePolicy::First && opened->duration_seconds == 60);
    CHECK(roll_reference(opened->spec) == roll_reference(round.spec));

    for (const auto policy : {DuplicatePolicy::First, DuplicatePolicy::Best, DuplicatePolicy::Last}) {
        Round plain = round;
        plain.spec = {{200, 1000}, "Shard (% of dusk)", std::nullopt};
        plain.settings = {policy, WinnerOrder::Low, 0};
        const auto notice = referenced_opening_announcement(plain);
        const auto parsed = parse_incoming_opening(notice.plain);
        CHECK(parsed && parsed->referenced && !parsed->spec.item && parsed->duplicates == policy && parsed->duration_seconds == 0);
        CHECK(parsed->order == WinnerOrder::Low && roll_reference(parsed->spec) == roll_reference(plain.spec));
    }

    CHECK(!parse_incoming_opening(text.plain + " [DW1 37ec069a4e4fb772]"));
    const auto old = parse_incoming_opening("Loot roll open for Crown. Use /random 500. Highest roll wins.");
    CHECK(old && !old->referenced);
}

void referenced_notices() {
    const RollReference reference{{200, 1100}, "Primordial Substance (Shimmering)"};
    const std::string label = reference.label + " (/random 200 1100)";
    const auto check = [](const ReferencedNotice& notice, const std::string& expected) {
        const auto body = referenced_notice_text(notice);
        CHECK(body && *body == expected && chat_command(AnnouncementChannel::Group, *body));
        CHECK(body->find("Dicewatch round ") == std::string::npos && body->find("[DW1") == std::string::npos);
        const auto decoded = parse_referenced_notice(*body);
        CHECK(decoded && decoded->kind == notice.kind && decoded->reference == notice.reference &&
              decoded->seconds == notice.seconds && decoded->leader_value == notice.leader_value &&
              decoded->player == notice.player && decoded->tied == notice.tied && decoded->roll_value == notice.roll_value);
    };
    check({RoundNoticeKind::Timer, reference, 20}, "Loot roll for " + label + " now ends in 20 seconds.");
    check({RoundNoticeKind::Timer, reference}, "Loot roll for " + label + " now has no time limit.");
    check({RoundNoticeKind::ClosedOnly, reference}, "Loot roll closed for " + label + ".");
    check({RoundNoticeKind::Closed, reference}, "Loot roll closed for " + label + ". No eligible rolls.");
    check({RoundNoticeKind::Closed, reference, -1, 938, "Wren"}, "Loot roll closed for " + label + ". Roll winner Wren (938).");
    check({RoundNoticeKind::Closed, reference, -1, 734, {}, true}, "Loot roll closed for " + label + ". Roll tie at 734.");
    check({RoundNoticeKind::Closed, reference, -1, 1100}, "Loot roll closed for " + label + ". Winning roll was 1100.");
    check({RoundNoticeKind::Withdrawn, reference, -1, -1, "Wren"}, "Wren withdrew from the loot roll for " + label + '.');
    check({RoundNoticeKind::PassRequest, reference, -1, -1, {}, false, 938}, "Please withdraw my roll of 938 for " + label + '.');
    check({RoundNoticeKind::PassDenied, reference, -1, -1, {}, false, 938}, "Your roll of 938 for " + label + " could not be withdrawn.");
    check({RoundNoticeKind::PassRequest, {{0, 1}, "Gem"}, -1, -1, {}, false, 0},
          "Please withdraw my roll of 0 for Gem (/random 1).");

    const auto safe = roll_reference({{0, 1100}, "  Gem (/random 43); ${Me.Name}  ", std::nullopt});
    CHECK(countdown_text(reference, 20) == "[Primordial Substance (Shimmering)] (/random 200 1100) closes in 20s");
    CHECK(countdown_text({{0, 500}, "Blade"}, 10) == "[Blade] (/random 500) closes in 10s");
    CHECK(chat_command(AnnouncementChannel::Raid, *countdown_text(safe, 19)));
    CHECK(!parse_referenced_notice(*countdown_text(reference, 10)));
    CHECK(!countdown_text(reference, 0) && !countdown_text(reference, 3601));
    CHECK(!countdown_text({{0, 500}, "Gem; /say"}, 10));
    const auto text = referenced_notice_text({RoundNoticeKind::Timer, safe, 1});
    CHECK(text && chat_command(AnnouncementChannel::Raid, *text));
    CHECK(parse_referenced_notice(*text)->reference == safe);
    CHECK(!(safe == RollReference{{200, 1100}, safe.label}));
    CHECK(!referenced_notice_text({RoundNoticeKind::Timer, reference, 3601}));
    CHECK(!referenced_notice_text({RoundNoticeKind::Closed, reference, -1, 1110, "Wren"}));
    CHECK(!referenced_notice_text({RoundNoticeKind::PassRequest, reference}));
    CHECK(!referenced_notice_text({RoundNoticeKind::PassDenied, reference, -1, -1, {}, false, 199}));
    CHECK(!referenced_notice_text({RoundNoticeKind::Withdrawn, reference, -1, -1, "Wrong Name"}));
    CHECK(!referenced_notice_text({RoundNoticeKind::Timer, {{0, 1100}, "${Me.Name}; /say"}, 20}));
    for (const auto* invalid : {"Loot roll for Crown (/random 500) now ends in 01 seconds.",
                                "Loot roll for Crown (/random 0 500) now ends in 1 second.",
                                "Loot roll for Crown (/random 500 ) now ends in 1 second.",
                                "Loot roll closed for Crown (/random 500. Roll tie at 50.",
                                "Loot roll closed for Crown (/random 500). Roll tie at 501.",
                                "Loot roll closed for Crown (/random 100 500). Roll winner Wren (99).",
                                "Wrong name withdrew from the loot roll for Crown (/random 500).",
                                "Wren withdrew from the loot roll for Crown (/random 500). Extra",
                                "Please withdraw my roll of 099 for Crown (/random 500).",
                                "Please withdraw my roll of 501 for Crown (/random 500).",
                                "Your roll of 99 for Crown (/random 100 500) could not be withdrawn.",
                                "Your roll of 100 for Crown (/random 100 500) could not be withdrawn.\t"}) {
        CHECK(!parse_referenced_notice(invalid));
    }
}

void updates() {
    const IncomingUpdate update{token, 31, 21, 847, "Wren", true};
    const auto body = incoming_update_text(update);
    CHECK(body && chat_command(AnnouncementChannel::Raid, *body));
    const auto decoded = parse_incoming_update(*body);
    CHECK(decoded && decoded->token == token && decoded->revision == 31 && decoded->seconds == 21 &&
          decoded->leader_value == 847 && decoded->leader == "Wren" && decoded->tied);

    const auto untimed = incoming_update_text({long_token, 1, -1, -1, {}, false});
    CHECK(untimed);
    const auto untimed_decoded = parse_incoming_update(*untimed);
    CHECK(untimed_decoded && untimed_decoded->seconds == -1);
    const auto closed = incoming_update_text({long_token, 2, 0, 0, "Wren", false});
    CHECK(closed);
    const auto closed_decoded = parse_incoming_update(*closed);
    CHECK(closed_decoded && closed_decoded->seconds == 0);
    const auto unnamed = incoming_update_text({long_token, 3, 0, 42, {}, false});
    CHECK(unnamed);
    const auto unnamed_decoded = parse_incoming_update(*unnamed);
    CHECK(unnamed_decoded && unnamed_decoded->leader_value == 42 && unnamed_decoded->leader.empty());
    CHECK(!incoming_update_text({long_token, 0, 0, 1, "Wren", false}));
    CHECK(!incoming_update_text({long_token, 1, 0, -1, {}, true}));
    CHECK(!incoming_update_text({long_token, 1, 0, 1, "Wren;%t", false}));

    for (const auto* invalid : {"0 21 847 Wren 1", "31 -2 847 Wren 1", "31 3601 847 Wren 1", "31 21 32001 Wren 1",
                                "31  21 847 Wren 1", "31 21 847 Wren  1", "31 21 847 Wren 1 ",
                                "31 21 -1 - 1", "31 21 847 Wren;%t 0", "31 21 847 Wren 2", "31 21 847 Wren 1 extra"}) {
        CHECK(!parse_incoming_update(std::string("Dicewatch [DW1 ") + token + "] " + invalid));
    }
}

void passes() {
    constexpr std::string_view prefix = "/tell Raidleadr ";
    for (const auto kind : {IncomingPassKind::Request, IncomingPassKind::Accepted, IncomingPassKind::Denied}) {
        const auto command = incoming_pass_command("Raidleadr", {token, kind});
        CHECK(command && std::string_view(*command).substr(0, prefix.size()) == prefix);
        const auto decoded = parse_incoming_pass(std::string_view(*command).substr(prefix.size()));
        CHECK(decoded && decoded->kind == kind && decoded->token == token);
    }
    for (const auto* player : {"Raid leader", "/other", "Guild;%t", "Test\n/tell", "-Raider", ""}) {
        CHECK(!incoming_pass_command(player, {token, IncomingPassKind::Request}));
    }
    CHECK(!parse_incoming_pass(std::string("Dicewatch [DW1 ") + token + "] pass Wren"));
    CHECK(!parse_incoming_pass(std::string("Dicewatch [DW1 ") + token + "] pass\r"));

    for (const auto kind : {IncomingPassKind::Accepted, IncomingPassKind::Denied}) {
        const auto reply = incoming_pass_reply_text("Wren", {token, kind});
        CHECK(reply && chat_command(AnnouncementChannel::Raid, *reply) && !parse_incoming_pass(*reply));
        const auto parsed = parse_incoming_pass_reply(*reply);
        CHECK(parsed && parsed->pass.token == token && parsed->pass.kind == kind && parsed->recipient == "Wren");
    }
    CHECK(!incoming_pass_reply_text("Wren", {token, IncomingPassKind::Request}));
    CHECK(!incoming_pass_reply_text("Wren /say", {token, IncomingPassKind::Accepted}));
    for (const auto* invalid : {"pass", "pass accepted", "pass accepted ", "pass denied Wren Vael",
                                "pass accepted /Wren", "pass accepted Wren\r"}) {
        CHECK(!parse_incoming_pass_reply(std::string("Dicewatch [DW1 ") + token + "] " + invalid));
    }
}

} // namespace

int main() {
    try {
        packets();
        openings();
        numbered_openings();
        numbered_notices();
        referenced_openings();
        referenced_notices();
        updates();
        passes();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Dicewatch incoming protocol tests passed.\n";
    return EXIT_SUCCESS;
}
