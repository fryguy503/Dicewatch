#include "incoming_protocol.hpp"

#include <cstdlib>
#include <iostream>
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
        updates();
        passes();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Dicewatch incoming protocol tests passed.\n";
    return EXIT_SUCCESS;
}
