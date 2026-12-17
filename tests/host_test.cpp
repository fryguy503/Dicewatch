#include "hailstone_plugin.h"
#include "incoming_protocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

extern "C" {
std::uint32_t hailstone_plugin_abi();
void hailstone_plugin_set_host(const PluginHostApi* api);
void InitializePlugin() noexcept;
void ShutdownPlugin() noexcept;
void SetGameState(int game_state) noexcept;
void OnBeginZone() noexcept;
void OnZoned() noexcept;
void OnPulse() noexcept;
int OnPacket(int stream, int direction, HailstonePacket* packet) noexcept;
}

using HostValue = std::variant<bool, std::int64_t, std::string>;

struct HailstoneArgs {
    std::vector<HostValue> values;
};

struct Node {
    enum class Kind { Scalar, Object, Array };
    Kind kind = Kind::Scalar;
    HostValue value = false;
    std::map<std::string, Node> fields;
    std::vector<Node> items;

    const Node& at(const char* key) const { return fields.at(key); }
    bool boolean(const char* key) const { return std::get<bool>(at(key).value); }
    std::int64_t integer(const char* key) const { return std::get<std::int64_t>(at(key).value); }
    const std::string& string(const char* key) const { return std::get<std::string>(at(key).value); }
};

struct HailstoneOut {
    struct Scope {
        Node* node;
        std::string key;
    };
    Node root;
    std::vector<Scope> scopes;
    bool root_written = false;
};

namespace {

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) throw std::runtime_error("Line " + std::to_string(__LINE__) + ": " #__VA_ARGS__); \
} while (false)

constexpr std::uint32_t permission_mask =
    HAILSTONE_CAP_READ | HAILSTONE_CAP_COMMANDS | HAILSTONE_CAP_PACKETS | HAILSTONE_CAP_UI;
constexpr std::uint16_t random_reply_opcode = 0x106b;

Node& append(HailstoneOut& out, Node node) {
    if (out.scopes.empty()) {
        CHECK(!out.root_written);
        out.root_written = true;
        out.root = std::move(node);
        return out.root;
    }
    auto& scope = out.scopes.back();
    if (scope.node->kind == Node::Kind::Array) return scope.node->items.emplace_back(std::move(node));
    CHECK(scope.node->kind == Node::Kind::Object && !scope.key.empty());
    auto [entry, inserted] = scope.node->fields.emplace(std::move(scope.key), std::move(node));
    CHECK(inserted);
    scope.key.clear();
    return entry->second;
}

void begin_node(HailstoneOut& out, Node::Kind kind) {
    Node node;
    node.kind = kind;
    auto& inserted = append(out, std::move(node));
    out.scopes.push_back({&inserted, {}});
}

class TestProfile {
public:
    TestProfile() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        directory = std::filesystem::temp_directory_path() / ("dicewatch-host-" + std::to_string(nonce));
        CHECK(std::filesystem::create_directory(directory));
    }

    ~TestProfile() {
        std::error_code ignore;
        const auto ledger = directory / "loot-ledger";
        if (std::filesystem::is_directory(ledger, ignore)) {
            for (const auto& entry : std::filesystem::directory_iterator(ledger, ignore)) {
                std::filesystem::remove(entry.path(), ignore);
            }
        }
        std::filesystem::remove(ledger, ignore);
        std::filesystem::remove(directory / "dicewatch-settings.txt", ignore);
        std::filesystem::remove(directory, ignore);
    }

    TestProfile(const TestProfile&) = delete;
    TestProfile& operator=(const TestProfile&) = delete;

    std::filesystem::path directory;
};

class FakeHost {
public:
    std::uint32_t capabilities = permission_mask;
    std::int32_t game_state = GAMESTATE_INGAME;
    bool in_zone = true;
    bool in_raid = false;
    bool in_group = false;
    bool dice_command_reserved = false;
    std::uint32_t guild_id = std::numeric_limits<std::uint32_t>::max();
    std::string character = "Trust";
    std::vector<std::string> chat;
    std::vector<std::string> sent_commands;

    explicit FakeHost(const std::filesystem::path& directory) : profile_(directory.string()) {
        api_.abi = HAILSTONE_PLUGIN_ABI;
        api_.size = sizeof api_;
        api_.host = this;

        api_.caps = [](void* opaque) { return self(opaque).capabilities; };
        api_.write_chat = [](void* opaque, const char* line, std::uint32_t) { self(opaque).chat.emplace_back(line); };
        api_.do_command = [](void* opaque, const char* line) { self(opaque).sent_commands.emplace_back(line); };
        api_.get_player = [](void* opaque, HailstonePlayer* player) {
            const auto& fixture = self(opaque);
            CHECK(player->size == sizeof *player);
            player->spawn_id = 7;
            player->game_state = fixture.game_state;
            player->in_zone = fixture.in_zone ? 1 : 0;
            player->in_raid = fixture.in_raid ? 1 : 0;
            player->in_group = fixture.in_group ? 1 : 0;
            CHECK(fixture.character.size() < sizeof player->name);
            std::memcpy(player->name, fixture.character.c_str(), fixture.character.size() + 1);
            return 1;
        };
        api_.get_spawn = [](void* opaque, std::uint32_t id, HailstoneSpawn* spawn) {
            CHECK(spawn->size == sizeof *spawn);
            if (id != 7) return 0;
            spawn->guild_id = self(opaque).guild_id;
            return 1;
        };
        api_.character_config_dir = [](void* opaque, char* out, std::size_t capacity) {
            const auto& profile = self(opaque).profile_;
            CHECK(profile.size() < capacity);
            std::memcpy(out, profile.c_str(), profile.size() + 1);
            return static_cast<int>(profile.size());
        };

        api_.add_command = [](void* opaque, const char* name, HailstoneCommandFn fn, void* context) {
            auto& fixture = self(opaque);
            if (fixture.dice_command_reserved && std::string_view(name) == "/dice") return 0;
            return fixture.commands_.emplace(name, std::make_pair(fn, context)).second ? 1 : 0;
        };
        api_.remove_command = [](void* opaque, const char* name) { self(opaque).commands_.erase(name); };
        api_.add_ui_function = [](void* opaque, const char* name, HailstoneUiFn fn, void* context) {
            return self(opaque).functions_.emplace(name, std::make_pair(fn, context)).second ? 1 : 0;
        };
        api_.remove_ui_function = [](void* opaque, const char* name) { self(opaque).functions_.erase(name); };

        api_.arg = [](void*, const HailstoneArgs* args, std::size_t index, HailstoneValue* value) {
            if (index >= args->values.size()) return 0;
            const auto& arg = args->values[index];
            if (const auto* text = std::get_if<std::string>(&arg)) *value = {HAILSTONE_STRING, 0, 0, text->c_str()};
            else if (const auto* number = std::get_if<std::int64_t>(&arg)) *value = {HAILSTONE_INT, *number, 0, nullptr};
            else *value = {HAILSTONE_BOOL, std::get<bool>(arg) ? 1 : 0, 0, nullptr};
            return 1;
        };
        api_.out_begin_table = [](void*, HailstoneOut* out) { begin_node(*out, Node::Kind::Object); };
        api_.out_begin_array = [](void*, HailstoneOut* out) { begin_node(*out, Node::Kind::Array); };
        api_.out_key = [](void*, HailstoneOut* out, const char* key) {
            CHECK(!out->scopes.empty() && out->scopes.back().key.empty());
            out->scopes.back().key = key;
        };
        api_.out_end = [](void*, HailstoneOut* out) {
            CHECK(!out->scopes.empty() && out->scopes.back().key.empty());
            out->scopes.pop_back();
        };
        api_.out_value = [](void*, HailstoneOut* out, const HailstoneValue* value) {
            Node node;
            switch (value->kind) {
            case HAILSTONE_STRING: node.value = std::string(value->s); break;
            case HAILSTONE_INT: node.value = value->i; break;
            case HAILSTONE_BOOL: node.value = value->i != 0; break;
            default: throw std::runtime_error("Unexpected UI value type");
            }
            (void)append(*out, std::move(node));
        };
    }

    ~FakeHost() {
        ShutdownPlugin();
        hailstone_plugin_set_host(nullptr);
    }

    FakeHost(const FakeHost&) = delete;
    FakeHost& operator=(const FakeHost&) = delete;

    void initialize() {
        CHECK(hailstone_plugin_abi() == abi());
        hailstone_plugin_set_host(&api_);
        InitializePlugin();
        CHECK(commands_.count("/itemroll") == 1 && commands_.count("/dicewatch") == 1);
        CHECK(commands_.count("/dice") == (dice_command_reserved ? 0u : 1u));
        CHECK(functions_.count("state") == 1 && functions_.count("action") == 1);
        CHECK(functions_.count("ledger") == 1 && functions_.count("raid_summary") == 1);
        CHECK(functions_.count("view_flags") == 1 && functions_.count("view_state") == 1);
    }

    void shutdown() {
        ShutdownPlugin();
        CHECK(commands_.empty() && functions_.empty());
    }

    void command(const char* name, const std::string& args = {}) {
        const auto& [fn, context] = commands_.at(name);
        fn(context, args.c_str());
    }

    Node value(const char* method, std::vector<HostValue> values = {}) {
        const auto& [fn, context] = functions_.at(method);
        HailstoneOut out;
        const HailstoneArgs args{std::move(values)};
        CHECK(fn(context, &args, &out) == 1);
        CHECK(out.root_written && out.scopes.empty());
        return std::move(out.root);
    }

    Node model() { return value("state"); }

    void action(std::vector<HostValue> values) {
        const auto& [fn, context] = functions_.at("action");
        HailstoneOut out;
        const HailstoneArgs args{std::move(values)};
        CHECK(fn(context, &args, &out) == 0);
        CHECK(!out.root_written && out.scopes.empty());
    }

private:
    static constexpr std::uint32_t abi() { return HAILSTONE_PLUGIN_ABI; }
    static FakeHost& self(void* opaque) { return *static_cast<FakeHost*>(opaque); }

    std::string profile_;
    PluginHostApi api_{};
    std::map<std::string, std::pair<HailstoneCommandFn, void*>> commands_;
    std::map<std::string, std::pair<HailstoneUiFn, void*>> functions_;
};

std::array<std::uint8_t, 76> reply(std::uint32_t low, std::uint32_t high,
                                  std::uint32_t result, std::string_view player) {
    std::array<std::uint8_t, 76> payload{};
    const auto write_le32 = [&](std::size_t at, std::uint32_t value) {
        for (std::size_t n = 0; n < 4; ++n) {
            payload[at + n] = static_cast<std::uint8_t>(value & 0xff);
            value >>= 8;
        }
    };
    write_le32(0, low);
    write_le32(4, high);
    write_le32(8, result);
    CHECK(player.size() <= 64);
    for (std::size_t n = 0; n < player.size(); ++n) payload[12 + n] = static_cast<std::uint8_t>(player[n]);
    return payload;
}

void dispatch(std::array<std::uint8_t, 76> payload, int stream = HAILSTONE_STREAM_ZONE,
              int direction = HAILSTONE_IN, std::uint16_t opcode = random_reply_opcode,
              std::size_t size = 76, bool has_data = true) {
    auto* const data = has_data ? payload.data() : nullptr;
    HailstonePacket packet{opcode, data, size};
    const auto original = payload;
    CHECK(OnPacket(stream, direction, &packet) == 0);
    CHECK(packet.opcode == opcode && packet.size == size && packet.data == data && payload == original);
}

std::string stock_item_link(std::string_view label = "Greaves of the Vale") {
    // Tag code, five-character item ID and the remaining fixed-width hexadecimal fields.
    return std::string(1, '\x12') + "001BCD" + std::string(50, '0') + std::string(label) + '\x12';
}

bool unchanged(const Node& node) {
    return node.kind == Node::Kind::Scalar && std::get_if<bool>(&node.value) && !std::get<bool>(node.value);
}

void channel(std::string_view sender, std::string_view target, std::uint8_t id, std::string_view text,
             int direction = HAILSTONE_IN) {
    std::string payload(sender);
    payload += '\0';
    payload += target;
    payload += '\0';
    const auto header = payload.size();
    payload.append(21, '\0');
    payload[header + 8] = static_cast<char>(id);
    payload += text;
    payload.append(16, '\0'); // The text terminator and RoF2's reserved trailer.
    HailstonePacket packet{dicewatch::channel_message_opcode, reinterpret_cast<std::uint8_t*>(payload.data()), payload.size()};
    const auto original = payload;
    CHECK(OnPacket(HAILSTONE_STREAM_ZONE, direction, &packet) == 0);
    CHECK(packet.size == payload.size() && payload == original);
}

void incoming_participant_round() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.initialize();

    Tracker organizer;
    const auto now = Clock::now();
    Settings settings;
    settings.duration_seconds = 30;
    const std::string token = "1234567890abcdef12345678";
    const std::string second_token = "1234567890abcdef12345679";
    const auto item = stock_item_link();
    const auto opened = organizer.start(*parse_itemroll("200-1000 " + item).spec, settings, now);
    CHECK(opened.id != 0);
    const auto notice = incoming_opening_announcement(*organizer.find(opened.id), token);
    const auto rows = [&]() { return fake.value("action", {std::string("incoming")}).at("rounds").items; };
    const auto update = [&](std::uint64_t revision, int seconds, int value, std::string leader, bool tied,
                            std::string_view sender = "Wren", std::uint8_t lane = 15) {
        const auto message = incoming_update_text({token, revision, seconds, value, std::move(leader), tied});
        CHECK(message.has_value());
        channel(sender, {}, lane, *message);
    };
    channel("Trust", {}, 15, notice.with_item_link);
    channel("Wren", {}, 15, notice.with_item_link, HAILSTONE_OUT);
    CHECK(rows().empty());
    channel("Wren", {}, 15, notice.with_item_link);
    const auto first = rows().front();
    const auto id = first.integer("id");
    CHECK(first.string("label") == "Greaves of the Vale" && first.string("host") == "Wren");
    CHECK(first.string("item_tag") == item.substr(1, item.size() - 2));
    CHECK(first.string("channel") == "Raid say" && first.integer("time_left") > 0 && first.integer("time_left") <= 30);
    CHECK(first.boolean("can_roll") && !first.boolean("can_pass") && !fake.model().boolean("open"));
    channel("wren", {}, 15, notice.with_item_link);
    CHECK(rows().size() == 1 && rows().front().integer("id") == id);

    CHECK(fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    CHECK(!fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 1 && fake.sent_commands[0] == "/random 200 1000");
    CHECK(rows().front().string("state") == "rolling");
    channel("Fenwick", {}, 15, incoming_opening_announcement(*organizer.find(opened.id), second_token).plain);
    CHECK(rows().size() == 2 && !rows().back().boolean("can_roll"));
    dispatch(reply(0, 1000, 777, "Trust"));
    CHECK(rows().front().integer("value") == -1);
    dispatch(reply(200, 1000, 847, "Trust"));
    CHECK(rows().front().integer("value") == 847 && rows().front().boolean("can_pass"));
    CHECK(rows().back().integer("value") == -1);
    update(1, 29, 847, "Trust", false);
    CHECK(rows().front().string("standing") == "leading");
    CHECK(rows().front().string("highest_player") == "You");
    update(2, 29, 847, "Trust", true);
    CHECK(rows().front().string("standing") == "tied");
    update(3, 29, 926, "Other", false, "Wrong");
    update(3, 29, 926, "Other", false, "Wren", 2);
    CHECK(rows().front().string("standing") == "tied");
    update(3, 29, 926, "Other", false);
    update(2, 30, 847, "Trust", true);
    CHECK(rows().front().string("standing") == "behind");
    CHECK(rows().front().integer("highest") == 926);

    fake.capabilities &= ~HAILSTONE_CAP_CHAT;
    CHECK(!rows().front().boolean("can_pass"));
    CHECK(!fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    CHECK(fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    CHECK(!fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    CHECK(fake.sent_commands.back() == *incoming_pass_command("Wren", {token, IncomingPassKind::Request}));
    const auto accept = *incoming_pass_reply_text("Trust", {token, IncomingPassKind::Accepted});
    channel("Fenwick", {}, 15, accept);
    channel("Wren", {}, 15, *incoming_pass_reply_text("Vael", {token, IncomingPassKind::Accepted}));
    CHECK(rows().front().string("state") == "passing");
    channel("Wren", {}, 15, accept);
    CHECK(rows().front().string("state") == "passed" && rows().front().integer("value") == 847);
    update(4, 0, 926, "Other", false);
    channel("Wren", {}, 15, notice.with_item_link);
    CHECK(!rows().front().boolean("open") && rows().size() == 2);
    CHECK(rows().back().boolean("can_roll"));

    channel("Fenwick", {}, 2, "Loot roll open for Old Staff. Use /random 500. Lowest roll wins.");
    CHECK(rows().back().boolean("can_roll") && rows().back().string("order") == "low");
    dispatch(reply(0, 500, 16, "Trust"));
    dispatch(reply(0, 500, 27, "Wren"));
    CHECK(rows().back().string("standing") == "leading" && !rows().back().boolean("can_pass"));
    dispatch(reply(0, 500, 9, "Other"));
    CHECK(rows().back().string("standing") == "behind" && !rows().back().boolean("can_roll"));
    fake.shutdown();
}

void lean_tracker_views() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.initialize();
    const auto flags = [&] { return std::get<std::int64_t>(fake.value("view_flags").value); };
    const auto read = [&](std::int64_t known = 0, const char* panel = "round", std::int64_t ranked = 1, std::int64_t log = 1) {
        return fake.value("view_state", {known, std::string(panel), ranked, log});
    };
    CHECK(flags() == 0);
    const auto hidden = read();
    CHECK(!hidden.boolean("open") && hidden.integer("revision") > 0 && hidden.fields.size() == 2);
    CHECK(unchanged(read(hidden.integer("revision"))));
    CHECK(fake.model().fields.size() == 1 && !fake.model().boolean("open"));
    fake.command("/itemroll", "200 Paged trophy");
    fake.action({std::string("layout"), std::string("both"), false});
    CHECK(flags() == 1);
    const auto empty = read(hidden.integer("revision"));
    CHECK(empty.boolean("open") && empty.boolean("ready") && !empty.fields.count("history"));
    CHECK(empty.at("announcements").fields.count("start_mode") && !empty.at("announcements").fields.count("start_preview"));
    CHECK(empty.at("current").integer("ranked_total") == 0 && !empty.at("current").fields.count("leader_value"));
    const auto id = empty.integer("selected");
    for (std::uint32_t i = 1; i <= 19; ++i) {
        const auto name = std::string("Raider") + static_cast<char>('A' + i);
        dispatch(reply(0, 200, i, name));
    }
    const auto paged = read(empty.integer("revision"), "round", 2, 3);
    const auto page_revision = paged.integer("revision");
    const auto& current = paged.at("current");
    CHECK(page_revision > empty.integer("revision") && current.integer("ranked_total") == 19 &&
          current.integer("log_total") == 19 && current.integer("leader_value") == 19);
    CHECK(current.integer("ranked_page") == 2 && current.integer("log_page") == 3);
    CHECK(current.at("ranked").items.size() == 8 && current.at("ranked").items.front().integer("rank") == 9 &&
          current.at("log").items.size() == 3 && current.at("log").items.front().integer("value") == 3);
    CHECK(unchanged(read(page_revision, "round", 2, 3)));
    const auto legacy = fake.model();
    CHECK(legacy.fields.count("history") && legacy.at("current").at("ranked").items.size() == 19 &&
          legacy.at("current").at("log").items.size() == 19 && legacy.at("announcements").fields.count("award_preview"));
    const auto clamped = read(page_revision, "round", 999, -4);
    CHECK(clamped.at("current").integer("ranked_page") == 3 && clamped.at("current").integer("log_page") == 1);
    fake.action({std::string("timer"), id, std::int64_t(60)});
    CHECK(read().at("current").integer("remaining") == 60);
    const auto settings = read(clamped.integer("revision"), "settings");
    CHECK(settings.at("announcements").fields.count("start_preview") &&
          settings.at("announcements").fields.count("clipboard_available") && !settings.at("current").fields.count("ranked"));
    fake.capabilities &= ~HAILSTONE_CAP_COMMANDS;
    CHECK(!read(settings.integer("revision"), "settings").boolean("ready"));
    fake.capabilities |= HAILSTONE_CAP_COMMANDS;
    fake.action({std::string("end"), id});
    const auto closed = read();
    CHECK(closed.at("current").boolean("closed") && closed.at("current").string("leader").find("Winner: ") == 0 &&
          closed.at("current").fields.count("summary") && closed.at("current").fields.count("key"));
    CHECK(read(closed.integer("revision"), "results").at("current").fields.count("summary"));
    fake.action({std::string("layout"), std::string("both"), true});
    const auto mini = read();
    CHECK(mini.boolean("mini") && !mini.at("current").fields.count("ranked") && !mini.at("current").fields.count("log") &&
          mini.at("current").integer("log_total") == 19 && mini.at("current").fields.count("summary"));
    fake.command("/dicewatch", "hide");
    CHECK(flags() == 0 && !read(mini.integer("revision")).boolean("open"));
}

void conditional_incoming_views() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.initialize();
    const auto flags = [&] { return std::get<std::int64_t>(fake.value("view_flags").value); };
    const auto read = [&](std::int64_t revision = 0) {
        return fake.value("action", {std::string("incoming"), revision});
    };
    const auto initial = read();
    CHECK(flags() == 0 && initial.at("rounds").items.empty());
    CHECK(unchanged(read(initial.integer("content_revision"))));

    Tracker organizer;
    const auto round = organizer.start(*parse_itemroll("200-1000 Trophy").spec, {}, Clock::now());
    CHECK(round.id != 0);
    const std::string token = "1234567890abcdef12345678";
    channel("Wren", {}, 15, incoming_opening_announcement(*organizer.find(round.id), token).plain);
    const auto opened = read(initial.integer("content_revision"));
    const auto notice_revision = opened.integer("revision");
    const auto id = opened.at("rounds").items.front().integer("id");
    CHECK(flags() == 2 && opened.at("rounds").items.front().boolean("can_roll"));
    CHECK(unchanged(read(opened.integer("content_revision"))));
    CHECK(fake.value("action", {std::string("incoming")}).at("rounds").items.size() == 1);

    fake.command("/itemroll", "200-1000 Conflicting range");
    const auto conflict = read(opened.integer("content_revision"));
    CHECK(flags() == 3 && conflict.integer("revision") == notice_revision &&
          !conflict.at("rounds").items.front().boolean("can_roll"));
    CHECK(!fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    const auto ready = read(conflict.integer("content_revision"));
    CHECK(ready.at("rounds").items.front().boolean("can_roll") && ready.integer("revision") == notice_revision);
    CHECK(fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    const auto pending = read(ready.integer("content_revision"));
    CHECK(pending.at("rounds").items.front().string("state") == "rolling");
    dispatch(reply(200, 1000, 847, "Trust"));
    const auto rolled = read(pending.integer("content_revision"));
    CHECK(rolled.at("rounds").items.front().boolean("can_pass"));
    fake.capabilities &= ~HAILSTONE_CAP_CHAT;
    const auto revoked = read(rolled.integer("content_revision"));
    CHECK(!revoked.at("rounds").items.front().boolean("can_pass") && revoked.integer("revision") == notice_revision);
    CHECK(!fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    CHECK(fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    channel("Wren", {}, 15, *incoming_pass_reply_text("Trust", {token, IncomingPassKind::Accepted}));
    const auto passed = read(revoked.integer("content_revision"));
    CHECK(passed.at("rounds").items.front().string("state") == "passed" && passed.integer("revision") == notice_revision);
    channel("Wren", {}, 15, *incoming_update_text({token, 1, 0, 900, "Fenwick", false}));
    fake.command("/dicewatch", "hide");
    const auto closed = read(passed.integer("content_revision"));
    CHECK(flags() == 2 && !closed.at("rounds").items.front().boolean("open") && closed.integer("revision") == notice_revision);
    CHECK(unchanged(read(closed.integer("content_revision"))));
    fake.game_state = GAMESTATE_CHARSELECT;
    SetGameState(GAMESTATE_CHARSELECT);
    CHECK(flags() == 0 && read(closed.integer("content_revision")).at("rounds").items.empty());
}

void incoming_host_withdrawal() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_raid = true;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("raid"),
                                std::string("off"), std::string("say")}).boolean("ok"));
    fake.command("/itemroll", "500 " + stock_item_link());
    const auto opening = parse_incoming_opening(std::string_view(fake.sent_commands.at(0)).substr(6));
    CHECK(opening && opening->referenced && opening->round_number == 0 && opening->token.empty() && opening->spec.item);
    const auto reference = roll_reference(opening->spec);
    const auto request = referenced_notice_text({RoundNoticeKind::PassRequest, reference, -1, -1, {}, false, 469});
    CHECK(request);
    dispatch(reply(0, 500, 469, "Wren"));
    dispatch(reply(0, 500, 218, "Vael"));
    channel("Wren", "SomeoneElse", 7, *request);
    channel("Wren", "Trust", 14, *request);
    CHECK(fake.model().at("current").at("ranked").items.size() == 2);
    channel("wren", "TRUST", 7, *request);
    CHECK(fake.model().at("current").at("ranked").items.size() == 1);
    dispatch(reply(0, 500, 499, "Wren"));
    CHECK(fake.model().at("current").at("ranked").items.front().string("player") == "Vael");
    CHECK(fake.model().at("current").at("log").items.back().string("status") == "Passed");
    OnPulse();
    CHECK(fake.sent_commands.size() == 2 && fake.sent_commands.back().find("/rsay ") == 0);
    const auto response = parse_referenced_notice(std::string_view(fake.sent_commands.back()).substr(6));
    CHECK(response && response->kind == RoundNoticeKind::Withdrawn && response->reference.range == reference.range &&
          response->reference.label == reference.label && response->player == "wren");

    channel("NeverRolled", "Trust", 7, *request);
    std::this_thread::sleep_for(std::chrono::milliseconds(690));
    OnPulse();
    CHECK(fake.sent_commands.size() == 3 && fake.sent_commands.back() ==
          "/tell NeverRolled Your roll of 469 for Greaves of the Vale (/random 500) could not be withdrawn.");
    fake.action({std::string("end"), fake.model().integer("selected")});
    const auto key = fake.model().at("current").string("key");
    std::this_thread::sleep_for(std::chrono::milliseconds(690));
    OnPulse();
    CHECK(fake.sent_commands.size() == 4);
    const auto final = parse_referenced_notice(std::string_view(fake.sent_commands.back()).substr(6));
    CHECK(final && final->kind == RoundNoticeKind::Closed && final->reference.range == reference.range &&
          final->reference.label == reference.label && final->leader_value == 218 && final->player == "Vael");
    fake.shutdown();

    fake.initialize();
    fake.command("/dicewatch");
    const auto ledger = fake.value("ledger", {key}).at("selected");
    CHECK(ledger.at("ranked").items.front().string("player") == "Vael");
    CHECK(ledger.at("log").items.back().string("status") == "Passed");
    fake.shutdown();
}

void group_roll_chat() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("group"),
                                std::string("send"), std::string("group")}).boolean("ok"));
    fake.action({std::string("defaults"), std::string("best"), std::string("high"), std::int64_t(60)});

    const auto item = stock_item_link("Primordial Substance");
    fake.command("/itemroll", "1100 " + item);
    CHECK(fake.sent_commands.size() == 1);
    const auto& opened = fake.sent_commands.front();
    CHECK(opened == "/gsay Loot roll open for " + item +
                    ". Use /random 1100. Highest roll wins. Ends in 60 seconds. Best roll per player counts.");
    const auto parsed = parse_incoming_opening(std::string_view(opened).substr(6));
    CHECK(parsed && parsed->referenced && parsed->round_number == 0 && parsed->token.empty() &&
          parsed->duplicates == DuplicatePolicy::Best);

    dispatch(reply(0, 1100, 558, "Trust"));
    OnPulse();
    CHECK(fake.sent_commands.size() == 1);
    dispatch(reply(0, 1100, 734, "Wren"));
    dispatch(reply(0, 1100, 301, "wren"));
    dispatch(reply(0, 1100, 734, "Vael"));
    std::this_thread::sleep_for(std::chrono::milliseconds(690));
    OnPulse();
    CHECK(fake.sent_commands.size() == 1);
    const auto before_close = fake.model();
    const auto& ranked = before_close.at("current").at("ranked").items;
    CHECK(ranked.size() == 3 && ranked.at(0).integer("value") == 734 && ranked.at(1).integer("rank") == 1);

    const auto id = before_close.integer("selected");
    fake.action({std::string("timer"), id, std::int64_t(1)});
    OnPulse();
    CHECK(fake.sent_commands.size() == 2);
    CHECK(fake.sent_commands.back() == "/gsay Loot roll for Primordial Substance (/random 1100) now ends in 1 second.");
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    OnPulse();
    CHECK(fake.model().at("current").boolean("closed") && fake.sent_commands.size() == 3);
    CHECK(fake.sent_commands.back() == "/gsay Loot roll closed for Primordial Substance (/random 1100). Roll tie at 734.");
    OnPulse();
    CHECK(fake.sent_commands.size() == 3);

    const auto key = fake.model().at("current").string("key");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Wren")}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 4);
    CHECK(fake.sent_commands.back().find("/gsay Awarded " + item + " to Wren.") == 0);
    CHECK(std::none_of(fake.sent_commands.begin(), fake.sent_commands.end(), [](const std::string& line) {
        return line.find("[DW1 ") != std::string::npos || line.find("Dicewatch round ") != std::string::npos;
    }));
}

void numbered_incoming_round() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();

    Tracker organizer;
    const auto item = stock_item_link();
    const auto opened = organizer.start(*parse_itemroll("1100 " + item).spec,
                                        {DuplicatePolicy::Best, WinnerOrder::High, 60}, Clock::now());
    constexpr std::uint64_t number = 42;
    const auto notice = numbered_opening_announcement(*organizer.find(opened.id), number);
    channel("Wren", {}, 2, notice.with_item_link);
    const auto row = [&] { return fake.value("action", {std::string("incoming")}).at("rounds").items.front(); };
    const auto id = row().integer("id");
    CHECK(row().string("item_tag") == item.substr(1, item.size() - 2));
    CHECK(row().string("standings_source") == "nearby" && row().boolean("can_roll"));
    CHECK(fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 1 && fake.sent_commands.back() == "/random 1100");
    dispatch(reply(0, 1100, 558, "Trust"));
    CHECK(row().string("standing") == "leading" && row().integer("value") == 558 && row().boolean("can_pass"));
    dispatch(reply(0, 1100, 468, "Vael"));
    dispatch(reply(0, 1100, 558, "Vael"));
    CHECK(row().string("standing") == "tied" && row().integer("highest") == 558);
    dispatch(reply(0, 1100, 734, "Fenwick"));
    CHECK(row().string("standing") == "behind" && row().integer("highest") == 734);

    fake.capabilities &= ~HAILSTONE_CAP_CHAT;
    CHECK(!row().boolean("can_pass"));
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    CHECK(fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 2 &&
          fake.sent_commands.back() == "/tell Wren Please withdraw my roll for Dicewatch round 42.");
    CHECK(row().string("state") == "passing");

    channel("Other", {}, 2, "Trust withdrew from Dicewatch round 42.");
    channel("Wren", {}, 15, "Trust withdrew from Dicewatch round 42.");
    CHECK(row().string("state") == "passing");
    channel("Wren", {}, 2, "Fenwick withdrew from Dicewatch round 42.");
    CHECK(row().string("highest_player") == "Tie" && row().integer("highest") == 558);
    channel("Wren", {}, 2, "Trust withdrew from Dicewatch round 42.");
    CHECK(row().string("state") == "passed" && row().integer("value") == 558);
    CHECK(row().string("highest_player") == "Vael");

    channel("Other", {}, 2, "Dicewatch round 42 is closed. Roll winner Raider (812).");
    CHECK(row().boolean("open") && row().string("standings_source") == "nearby");
    channel("Wren", {}, 2, "Dicewatch round 42 is closed. Roll winner Raider (812).");
    CHECK(!row().boolean("open") && row().string("standings_source") == "organizer" &&
          row().integer("highest") == 812 && row().string("highest_player") == "Raider");
    OnPulse();
    CHECK(fake.sent_commands.size() == 2);
}

void referenced_incoming_round() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();

    Tracker organizer;
    const auto item = stock_item_link("Primordial Substance");
    const auto first = organizer.start(*parse_itemroll("1100 " + item).spec,
                                       {DuplicatePolicy::Best, WinnerOrder::High, 60}, Clock::now());
    const auto second = organizer.start(*parse_itemroll("200-1100 " + item).spec, {}, Clock::now());
    CHECK(first.id && second.id);
    const auto opening = referenced_opening_announcement(*organizer.find(first.id));
    channel("Wren", {}, 2, opening.with_item_link);
    channel("Wren", {}, 2, referenced_opening_announcement(*organizer.find(second.id)).with_item_link);
    const auto rows = [&] { return fake.value("action", {std::string("incoming")}).at("rounds").items; };
    const auto id = rows().front().integer("id");
    CHECK(rows().size() == 2 && rows().front().string("item_tag") == item.substr(1, item.size() - 2));
    CHECK(fake.value("action", {std::string("incoming_roll"), id}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 1 && fake.sent_commands.back() == "/random 1100");
    dispatch(reply(0, 1100, 558, "Trust"));
    dispatch(reply(0, 1100, 468, "Vael"));
    dispatch(reply(0, 1100, 558, "Vael"));
    CHECK(rows().front().string("standing") == "tied" && rows().front().boolean("can_pass"));
    CHECK(fake.value("action", {std::string("incoming_pass"), id}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 2 &&
          fake.sent_commands.back() == "/tell Wren Please withdraw my roll of 558 for Primordial Substance (/random 1100).");
    channel("Wren", "Trust", 7, "Your roll of 555 for Primordial Substance (/random 1100) could not be withdrawn.");
    CHECK(rows().front().string("state") == "passing");
    channel("Wren", {}, 2, "Trust withdrew from the loot roll for Primordial Substance (/random 200 1100).");
    channel("Wren", {}, 15, "Trust withdrew from the loot roll for Primordial Substance (/random 1100).");
    CHECK(rows().front().string("state") == "passing");
    channel("Wren", {}, 2, "Trust withdrew from the loot roll for Primordial Substance (/random 1100).");
    CHECK(rows().front().string("state") == "passed" && rows().front().string("highest_player") == "Vael");

    const std::string first_result = "Loot roll closed for Primordial Substance (/random 1100). Roll winner Wren (812).";
    channel("Other", {}, 2, first_result);
    CHECK(rows().front().boolean("open") && rows().front().string("standings_source") == "nearby");
    channel("Wren", {}, 2, first_result);
    CHECK(!rows().front().boolean("open") && rows().front().string("standings_source") == "organizer" &&
          rows().front().integer("highest") == 812 && rows().back().boolean("open"));
    dispatch(reply(200, 1100, 900, "Fenwick"));
    const std::string quiet_close = "Loot roll closed for Primordial Substance (/random 200 1100).";
    channel("Other", {}, 2, quiet_close);
    channel("Wren", {}, 15, quiet_close);
    CHECK(rows().back().boolean("open"));
    channel("Wren", {}, 2, quiet_close);
    CHECK(!rows().back().boolean("open") && rows().back().string("standings_source") == "nearby" &&
          rows().back().integer("highest") == 900 && !rows().back().boolean("can_roll"));
    channel("Wren", {}, 2, opening.with_item_link);
    CHECK(rows().size() == 3 && rows().back().integer("id") != id &&
          rows().back().boolean("can_roll") && rows().back().integer("highest") == -1);
    OnPulse();
    CHECK(fake.sent_commands.size() == 2);
}

void repeated_reference_withdrawal() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("group"),
                                std::string("off"), std::string("say")}).boolean("ok"));

    fake.command("/itemroll", "500 Repeated item");
    dispatch(reply(0, 500, 469, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    fake.command("/itemroll", "500 Repeated item");
    CHECK(fake.sent_commands.size() == 1);
    OnPulse();
    CHECK(fake.sent_commands.size() == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(690));
    OnPulse();
    CHECK(fake.sent_commands.size() == 3);
    CHECK(fake.sent_commands[1] == "/gsay Loot roll closed for Repeated item (/random 500). Roll winner Wren (469).");
    CHECK(fake.sent_commands[2].find("/gsay Loot roll open for Repeated item. ") == 0);
    dispatch(reply(0, 500, 469, "Wren"));
    dispatch(reply(0, 500, 470, "Vael"));
    channel("Wren", "Trust", 7, "Please withdraw my roll of 469 for Repeated item (/random 500).");
    CHECK(fake.model().at("current").at("ranked").items.size() == 2);
    channel("Vael", "Trust", 7, "Please withdraw my roll of 470 for Repeated item (/random 500).");
    CHECK(fake.model().at("current").at("ranked").items.size() == 1 &&
          fake.model().at("current").at("ranked").items.front().string("player") == "Wren");
}

void commands_roll_packets_and_ui() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.initialize();
    CHECK(!fake.model().boolean("open"));
    fake.command("/dice");
    CHECK(fake.model().boolean("open"));
    fake.command("/dice", "hide");
    CHECK(!fake.model().boolean("open"));

    fake.command("/itemroll", "1000 Trust's armor");
    auto state = fake.model();
    CHECK(state.boolean("open") && state.boolean("ready"));
    const auto first = state.integer("selected");
    CHECK(first > 0 && state.at("current").integer("low") == 0 && state.at("current").integer("high") == 1000);
    CHECK(state.at("current").string("order") == "high");
    CHECK(state.at("current").string("label") == "Trust's armor" && !state.at("current").boolean("linked"));

    fake.command("/itemroll", "200-1000 " + stock_item_link());
    state = fake.model();
    const auto second = state.integer("selected");
    CHECK(second > first && state.at("current").boolean("linked"));
    CHECK(state.at("current").string("label") == "Greaves of the Vale");
    CHECK(state.at("current").integer("low") == 200 && state.at("current").integer("high") == 1000);

    fake.command("/itemroll", "200-1000 Another round");
    state = fake.model();
    CHECK(state.boolean("error") && state.at("rounds").items.size() == 2);
    CHECK(state.at("current").string("label") == "Greaves of the Vale");
    CHECK(fake.chat.back().find("already uses") != std::string::npos);

    // A decoded Bastion/RoF2 reply for 0-1000 belongs to the first round while the second is selected.
    dispatch(reply(0, 1000, 921, "Trust"));
    dispatch(reply(200, 1000, 731, "Wren"));
    dispatch(reply(200, 1000, 999, "wren"));
    state = fake.model();
    CHECK(state.at("rounds").items.at(0).integer("total") == 1);
    CHECK(state.at("current").integer("total") == 2 && state.at("current").integer("counted") == 1);
    CHECK(state.at("current").at("ranked").items.at(0).integer("value") == 731);
    CHECK(state.at("current").at("log").items.at(0).string("status") == "Duplicate");

    const auto valid = reply(200, 1000, 800, "Second");
    dispatch(valid, HAILSTONE_STREAM_WORLD);
    dispatch(valid, HAILSTONE_STREAM_ZONE, HAILSTONE_OUT);
    dispatch(valid, HAILSTONE_STREAM_ZONE, HAILSTONE_IN, 0x106a);
    dispatch(valid, HAILSTONE_STREAM_ZONE, HAILSTONE_IN, random_reply_opcode, 75);
    dispatch(valid, HAILSTONE_STREAM_ZONE, HAILSTONE_IN, random_reply_opcode, 77);
    dispatch(valid, HAILSTONE_STREAM_ZONE, HAILSTONE_IN, random_reply_opcode, 76, false);
    CHECK(OnPacket(HAILSTONE_STREAM_ZONE, HAILSTONE_IN, nullptr) == 0);
    dispatch(reply(1, 1000, 800, "Second"));
    dispatch(reply(200, 1000, 1001, "Second"));
    dispatch(reply(200, 1000, 199, "Second"));
    dispatch(reply(1000, 200, 400, "Second"));
    dispatch(reply(200, 0xffffffffu, 800, "Second"));
    dispatch(reply(200, 1000, 800, ""));
    dispatch(reply(200, 1000, 800, std::string(64, 'X')));
    dispatch(reply(200, 1000, 800, "Bad\nName"));
    CHECK(fake.model().at("current").integer("total") == 2);

    fake.action({std::string("select"), first});
    state = fake.model();
    const auto& ranked = state.at("current").at("ranked").items.at(0);
    CHECK(ranked.string("player") == "Trust" && ranked.integer("value") == 921);

    fake.action({std::string("timer"), first, std::int64_t(3600)});
    CHECK(fake.model().at("current").integer("remaining") > 0);
    fake.action({std::string("timer"), second, std::int64_t(1)});
    CHECK(fake.model().boolean("error"));
    fake.action({std::string("timer"), first, std::int64_t(0)});
    CHECK(fake.model().at("current").integer("remaining") == -1);
    fake.action({std::string("end"), first});
    CHECK(fake.model().at("current").boolean("closed"));
    CHECK(fake.model().at("history").items.at(0).string("summary").find("921") != std::string::npos);
    fake.action({std::string("select"), second});
    CHECK(!fake.model().at("current").boolean("closed"));
    fake.shutdown();
}

void reserved_dice_command() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.dice_command_reserved = true;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.model().boolean("open") && fake.model().boolean("ready"));
    fake.shutdown();
}

void zone_and_capability_changes() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.initialize();
    fake.command("/itemroll", "500 Loot");
    const auto original = fake.model().integer("selected");

    fake.in_zone = false;
    OnBeginZone();
    CHECK(!fake.model().boolean("ready"));
    dispatch(reply(0, 500, 220, "Zoning"));
    fake.command("/itemroll", "400 Other loot");
    CHECK(!fake.model().boolean("ready") && fake.model().at("rounds").items.size() == 1);
    CHECK(fake.model().at("current").integer("total") == 0);

    fake.in_zone = true;
    OnZoned();
    CHECK(fake.model().boolean("ready") && fake.model().integer("selected") == original);
    dispatch(reply(0, 500, 300, "Zoned"));
    CHECK(fake.model().at("current").integer("total") == 1);

    fake.capabilities &= ~HAILSTONE_CAP_PACKETS;
    dispatch(reply(0, 500, 400, "Denied"));
    CHECK(!fake.model().boolean("ready") && fake.model().at("current").integer("total") == 1);
    fake.capabilities = permission_mask;

    fake.game_state = GAMESTATE_CHARSELECT;
    fake.in_zone = false;
    SetGameState(GAMESTATE_CHARSELECT);
    CHECK(!fake.model().boolean("open"));
    fake.character = "Other";
    fake.game_state = GAMESTATE_INGAME;
    fake.in_zone = true;
    SetGameState(GAMESTATE_INGAME);
    fake.command("/dicewatch");
    CHECK(fake.model().boolean("ready") && fake.model().at("rounds").items.empty());
    CHECK(fake.model().at("history").items.empty());
}

void preferences() {
    TestProfile profile;
    {
        std::ofstream invalid(profile.directory / "dicewatch-settings.txt", std::ios::binary);
        invalid << "dicewatch1 best low 3601 both 1\n";
    }
    FakeHost fake(profile.directory);
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.model().at("defaults").string("duplicate") == "first");

    fake.action({std::string("defaults"), std::string("best"), std::string("low"), std::int64_t(12)});
    CHECK(fake.model().at("defaults").string("duplicate") == "best");
    fake.action({std::string("defaults"), std::string("broken"), std::string("high"), std::int64_t(0)});
    CHECK(fake.model().boolean("error") && fake.model().at("defaults").string("duplicate") == "best");
    fake.action({std::string("layout"), std::string("both"), true});
    CHECK(fake.model().boolean("mini") && fake.model().string("view") == "both");

    fake.action({std::string("hide")});
    CHECK(!fake.model().boolean("open"));
    fake.shutdown();
    fake.initialize();
    fake.command("/dicewatch");
    const auto state = fake.model();
    CHECK(state.boolean("mini") && state.string("view") == "both");
    CHECK(state.at("defaults").string("duplicate") == "best" && state.at("defaults").string("order") == "low");
    CHECK(state.at("defaults").integer("duration") == 12);
    fake.command("/itemroll", "2500 Lowest wins");
    CHECK(fake.model().at("current").string("order") == "low");
}

void loot_ledger_survives_relog() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.initialize();
    fake.command("/itemroll", "1000 Raid Blade");
    const auto initial = fake.model();
    const auto session = initial.string("ledger_session");
    CHECK(session.size() == 32);
    dispatch(reply(0, 1000, 921, "Trust"));
    dispatch(reply(0, 1000, 860, "Thalen"));
    dispatch(reply(0, 1000, 1000, "Trust"));
    fake.action({std::string("end"), initial.integer("selected")});

    const auto states = fake.value("ledger");
    CHECK(states.string("current_session") == session);
    CHECK(states.at("entries").items.size() == 1);
    const auto key = states.at("entries").items.front().string("key");
    const auto updated = fake.model();
    CHECK(updated.integer("ledger_revision") > initial.integer("ledger_revision"));
    CHECK(updated.at("current").string("key") == key);

    auto selected = fake.value("ledger", {key}).at("selected");
    CHECK(selected.string("leader").find("Trust") != std::string::npos);
    CHECK(selected.string("recipient").empty());
    CHECK(selected.at("log").items.front().string("status") == "Duplicate");
    CHECK(!fake.value("action", {std::string("award"), key, std::string("Injected\nLine")}).boolean("ok"));
    CHECK(fake.value("action", {std::string("award"), key, std::string("  Thalen  ")}).boolean("ok"));
    const auto stored = profile.directory / "loot-ledger" / (key + ".dwl");
    const auto backup = profile.directory / "loot-ledger" / "saved-receipt.bak";
    std::filesystem::rename(stored, backup);
    CHECK(std::filesystem::create_directory(stored));
    CHECK(!fake.value("action", {std::string("award"), key, std::string("Trust")}).boolean("ok"));
    CHECK(fake.value("ledger", {key}).at("selected").string("recipient") == "Thalen");
    CHECK(std::filesystem::remove(stored));
    std::filesystem::rename(backup, stored);
    auto export_pages = fake.value("raid_summary", {session});
    CHECK(!export_pages.items.empty());
    auto report = std::get<std::string>(export_pages.items.front().value);
    CHECK(report.find("Raid Blade") != std::string::npos && report.find("Trust") != std::string::npos &&
          report.find("Thalen") != std::string::npos);
    fake.shutdown();

    fake.initialize();
    fake.command("/dicewatch");
    const auto recovered = fake.value("ledger", {key});
    CHECK(recovered.string("current_session") != session);
    CHECK(recovered.at("sessions").items.size() == 2);
    selected = recovered.at("selected");
    CHECK(selected.string("session") == session && selected.string("recipient") == "Thalen");
    CHECK(selected.at("ranked").items.front().integer("value") == 921);
    CHECK(selected.at("log").items.size() == 3);
    CHECK(fake.model().at("rounds").items.empty());
    CHECK(fake.value("action", {std::string("award"), key, std::string{}}).boolean("ok"));
    CHECK(fake.value("ledger", {key}).at("selected").string("recipient").empty());

    fake.command("/itemroll", "500 Timed round");
    fake.action({std::string("timer"), fake.model().integer("selected"), std::int64_t(1)});
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    OnPulse();
    CHECK(fake.value("ledger").at("entries").items.front().string("status") == "Auto-ended");
    fake.shutdown();

    TestProfile other;
    FakeHost other_character(other.directory);
    other_character.initialize();
    other_character.command("/dicewatch");
    CHECK(other_character.value("ledger").at("entries").items.empty());
    CHECK(!other_character.value("action", {std::string("award"), key, std::string("Trust")}).boolean("ok"));
    other_character.shutdown();
}

void announcement_settings_and_delivery() {
    TestProfile profile;
    {
        std::ofstream legacy(profile.directory / "dicewatch-settings.txt", std::ios::binary);
        legacy << "dicewatch1 best high 30 both 0\n";
    }
    FakeHost fake(profile.directory);
    fake.initialize();
    fake.command("/dicewatch");
    const auto initial = fake.model();
    CHECK(initial.string("view") == "both" && initial.at("defaults").integer("duration") == 30);
    CHECK(initial.at("announcements").string("start_mode") == "off" && initial.at("announcements").string("award_mode") == "off");
    CHECK(initial.at("announcements").string("start_preview").find("/random 200 1000") != std::string::npos);
    CHECK(!fake.value("action", {std::string("announcements"), std::string("send"), std::string("/warn"),
                                 std::string("off"), std::string("say")}).boolean("ok"));
    CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("raid"),
                                std::string("send"), std::string("guild")}).boolean("ok"));

    fake.command("/itemroll", "100 Girdle");
    CHECK(fake.sent_commands.empty());
    auto notice = fake.model().at("announcement");
    CHECK(notice.string("kind") == "blocked" && notice.string("status").find("chat permission") != std::string::npos);
    fake.action({std::string("end"), fake.model().integer("selected")});
    CHECK(fake.model().at("announcement").integer("revision") == notice.integer("revision"));
    const auto stale = fake.value("action", {std::string("announcement_copy"), notice.integer("revision") + 1});
    CHECK(!stale.boolean("ok") && stale.string("message").find("announcement changed") != std::string::npos);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.action({std::string("announcement_dismiss"), notice.integer("revision")});
    fake.command("/itemroll", "500 Greaves");
    CHECK(fake.sent_commands.empty() && fake.model().at("announcement").string("status").find("needs a raid") != std::string::npos);

    fake.in_raid = true;
    fake.guild_id = 17;
    fake.command("/itemroll", "200-1000 Banner ${Me.Name} %t");
    CHECK(fake.sent_commands.size() == 1);
    const auto& opened = fake.sent_commands.front();
    CHECK(opened.find("/rsay ") == 0 && opened.find("/random 200 1000") != std::string::npos);
    CHECK(opened.find("30 seconds") != std::string::npos && opened.find("${") == std::string::npos && opened.find('%') == std::string::npos);
    CHECK(fake.model().at("announcement").string("kind") == "sent");
    fake.command("/itemroll", "200-1000 Already open");
    CHECK(fake.sent_commands.size() == 1);
    dispatch(reply(200, 1000, 921, "Trust"));
    dispatch(reply(200, 1000, 803, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    CHECK(fake.sent_commands.size() == 2 && fake.sent_commands.back().find("/rsay Loot roll closed for ") == 0);
    const auto key = fake.model().at("current").string("key");
    CHECK(!fake.value("action", {std::string("award"), key, std::string("invalid\nname")}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 2);
    CHECK(fake.value("action", {std::string("award"), key, std::string("Wren")}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 3);
    const auto& awarded = fake.sent_commands.back();
    CHECK(awarded.find("/guildsay ") == 0 && awarded.find("to Wren. Rolled 803.") != std::string::npos);
    CHECK(fake.model().at("announcement").string("event") == "award");
    CHECK(fake.value("action", {std::string("award"), key, std::string("wren")}).boolean("ok"));
    CHECK(fake.value("action", {std::string("award"), key, std::string()}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 3);

    fake.shutdown();
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.model().fields.count("announcement") == 0);
    const auto available = fake.model().at("announcements");
    CHECK(available.string("start_mode") == "send" && available.string("start_channel") == "raid");
    CHECK(available.string("award_mode") == "send" && available.string("award_channel") == "guild");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Trust")}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 3); // Editing a previous session stays local.
    if (!available.boolean("clipboard_available")) {
        CHECK(fake.value("action", {std::string("announcements"), std::string("copy"), std::string("raid"),
                                    std::string("off"), std::string("guild")}).boolean("ok"));
        fake.command("/itemroll", "2500 Copy demo");
        notice = fake.model().at("announcement");
        CHECK(notice.string("kind") == "blocked" && notice.string("message").find("/random 2500") != std::string::npos);
        CHECK(!fake.value("action", {std::string("announcement_copy"), notice.integer("revision")}).boolean("ok"));
        CHECK(fake.sent_commands.size() == 3);
    }
    fake.shutdown();
}

void optional_winner_announcements() {
    TestProfile profile;
    {
        std::ofstream legacy(profile.directory / "dicewatch-settings.txt", std::ios::binary);
        legacy << "dicewatch2 first high 0 ranked 0 send group send group\n";
    }
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.model().at("announcements").boolean("announce_winner"));
    const auto set_winner = [&](bool enabled) {
        CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("group"),
                                    std::string("send"), std::string("group"), enabled}).boolean("ok"));
    };
    set_winner(false);
    fake.shutdown();
    fake.initialize();
    fake.command("/dicewatch");
    const auto saved = fake.model().at("announcements");
    CHECK(!saved.boolean("announce_winner") && saved.string("start_mode") == "send" &&
          saved.string("start_channel") == "group" && saved.string("award_mode") == "send" &&
          saved.string("award_channel") == "group");

    fake.command("/itemroll", "500 " + stock_item_link());
    CHECK(fake.sent_commands.size() == 1);
    dispatch(reply(0, 500, 369, "Trust"));
    dispatch(reply(0, 500, 218, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    CHECK(fake.model().at("current").boolean("closed") && fake.sent_commands.size() == 1);
    const auto key = fake.model().at("current").string("key");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Trust")}).boolean("ok"));
    CHECK(fake.sent_commands.back() == "/gsay Awarded " + stock_item_link() + " to Trust. Rolled 369.");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Wren")}).boolean("ok"));
    CHECK(fake.sent_commands.back() == "/gsay Awarded " + stock_item_link() + " to Wren. Rolled 218.");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Bankalt")}).boolean("ok"));
    CHECK(fake.sent_commands.back() == "/gsay Awarded " + stock_item_link() + " to Bankalt.");
    CHECK(fake.sent_commands.size() == 4);

    fake.action({std::string("defaults"), std::string("first"), std::string("high"), std::int64_t(1)});
    fake.command("/itemroll", "500 Timer example");
    dispatch(reply(0, 500, 369, "Trust"));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    set_winner(true);
    OnPulse();
    CHECK(fake.model().at("current").boolean("closed") && fake.sent_commands.size() == 5);

    fake.command("/itemroll", "500 Winner enabled");
    dispatch(reply(0, 500, 369, "Trust"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    CHECK(fake.sent_commands.size() == 7);
    CHECK(fake.sent_commands.back() == "/gsay Loot roll closed for Winner enabled (/random 500). Roll winner Trust (369).");
}

void optional_countdown_and_close() {
    TestProfile profile;
    {
        std::ofstream legacy(profile.directory / "dicewatch-settings.txt", std::ios::binary);
        legacy << "dicewatch3 best low 30 both 0 send group off raid 0\n";
    }
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.in_group = true;
    fake.initialize();
    fake.command("/dicewatch");
    const auto initial = fake.model();
    CHECK(!initial.at("announcements").boolean("announce_countdown") && !initial.at("defaults").boolean("record_late"));
    CHECK(!initial.at("announcements").boolean("announce_winner") && initial.at("defaults").integer("duration") == 30);
    fake.command("/itemroll", "500 Quiet");
    fake.action({std::string("end"), fake.model().integer("selected")});
    const auto set = [&](bool winner, bool countdown) {
        CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("group"),
                                    std::string("off"), std::string("raid"), winner, countdown}).boolean("ok"));
    };
    set(false, true);
    OnPulse();
    CHECK(fake.sent_commands.size() == 1); // Do not revive an earlier quiet close.
    fake.shutdown();
    fake.initialize();
    fake.command("/itemroll", "200-1000 " + stock_item_link("Noctivagant Blade"));
    CHECK(fake.model().at("announcements").boolean("announce_countdown"));
    CHECK(!fake.model().at("announcements").boolean("announce_winner"));
    CHECK(!fake.model().at("defaults").boolean("record_late"));
    dispatch(reply(200, 1000, 510, "Wren"));
    OnPulse();
    CHECK(fake.sent_commands.size() == 2);
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    OnPulse();
    CHECK(fake.sent_commands.size() == 3 &&
          fake.sent_commands.back() == "/gsay Loot roll closed for Noctivagant Blade (/random 200 1000).");
    fake.shutdown();
    fake.initialize();
    fake.command("/dicewatch");
    set(true, true);
    fake.command("/itemroll", "500 Blade");
    dispatch(reply(0, 500, 300, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    CHECK(fake.sent_commands.size() == 5 &&
          fake.sent_commands.back() == "/gsay Loot roll closed for Blade (/random 500). Roll winner Wren (300).");
}

void optional_late_rolls() {
    using namespace dicewatch;
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.initialize();
    fake.command("/itemroll", "500 Quiet");
    const auto initial = fake.model();
    CHECK(!initial.at("announcements").boolean("announce_countdown") && !initial.at("defaults").boolean("record_late"));
    fake.action({std::string("end"), initial.integer("selected")});
    dispatch(reply(0, 500, 410, "Wren"));
    CHECK(fake.model().at("current").integer("total") == 0);
    const auto late = [&](bool enabled) {
        fake.action({std::string("defaults"), std::string("best"), std::string("high"), std::int64_t(0), enabled});
    };
    late(true);
    fake.shutdown();
    fake.initialize();
    fake.command("/itemroll", "500 Blade");
    CHECK(fake.model().at("defaults").boolean("record_late") && !fake.model().at("announcements").boolean("announce_countdown"));
    dispatch(reply(0, 500, 300, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    const auto closed = fake.model().at("current");
    const auto key = closed.string("key");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Wren")}).boolean("ok"));
    const auto revision = fake.model().integer("ledger_revision");
    dispatch(reply(0, 500, 490, "Wren"));
    dispatch(reply(0, 500, 500, "Fenwick"));
    OnPulse();
    const auto updated = fake.model();
    CHECK(updated.integer("ledger_revision") > revision);
    CHECK(updated.at("current").string("summary") == closed.string("summary"));
    CHECK(updated.at("current").at("log").items.front().string("status") == "Late");
    CHECK(updated.at("current").integer("counted") == 1 && updated.at("current").integer("total") == 3);
    const auto report = fake.value("raid_summary", {closed.string("session")});
    CHECK(std::get<std::string>(report.items.at(0).value).find("Fenwick") == std::string::npos);
    late(false);
    dispatch(reply(0, 500, 460, "Vael"));
    late(true);
    Tracker other;
    const auto incoming = other.start(*parse_itemroll("500 Gem").spec, {}, Clock::now());
    channel("Bryn", {}, 2, referenced_opening_announcement(*other.find(incoming.id)).plain);
    dispatch(reply(0, 500, 420, "Orla"));
    CHECK(fake.model().at("current").integer("total") == 3 && fake.sent_commands.empty());
    fake.shutdown();
    fake.initialize();
    fake.command("/dicewatch");
    const auto entry = fake.value("ledger", {key}).at("selected");
    CHECK(entry.string("recipient") == "Wren" && entry.string("date") == closed.string("date"));
    CHECK(entry.at("ranked").items.size() == 1 && entry.at("ranked").items.front().integer("value") == 300);
    CHECK(entry.at("log").items.size() == 3 && entry.at("log").items.front().string("status") == "Late");
}

void linked_announcement_delivery() {
    TestProfile profile;
    FakeHost fake(profile.directory);
    fake.capabilities |= HAILSTONE_CAP_CHAT;
    fake.initialize();
    fake.command("/dicewatch");
    CHECK(fake.value("action", {std::string("announcements"), std::string("send"), std::string("say"),
                                std::string("send"), std::string("say")}).boolean("ok"));

    const auto tag = stock_item_link();
    fake.command("/itemroll", "500 " + tag);
    CHECK(fake.sent_commands.size() == 1);
    CHECK(fake.sent_commands.front() ==
          "/say Loot roll open for " + tag + ". Use /random 500. Highest roll wins. First roll per player counts.");
    CHECK(fake.model().at("announcement").string("message") ==
          "Loot roll open for Greaves of the Vale. Use /random 500. Highest roll wins.");

    dispatch(reply(0, 500, 369, "Trust"));
    dispatch(reply(0, 500, 218, "Wren"));
    fake.action({std::string("end"), fake.model().integer("selected")});
    OnPulse();
    CHECK(fake.sent_commands.size() == 2 && fake.sent_commands.back().find("/say Loot roll closed for ") == 0);
    const auto key = fake.model().at("current").string("key");
    CHECK(fake.value("action", {std::string("award"), key, std::string("Wren")}).boolean("ok"));
    CHECK(fake.sent_commands.size() == 3);
    CHECK(fake.sent_commands.back() == "/say Awarded " + tag + " to Wren. Rolled 218.");
    CHECK(fake.model().at("announcement").string("message") ==
          "Awarded Greaves of the Vale to Wren. Rolled 218.");

    fake.command("/itemroll", "500 " + stock_item_link("Greaves; ${Target.Name}"));
    CHECK(fake.sent_commands.size() == 4);
    CHECK(fake.sent_commands.back() ==
          "/say Loot roll open for Greaves, $ {Target.Name}. Use /random 500. Highest roll wins. First roll per player counts.");
    CHECK(fake.model().at("announcement").string("kind") == "sent");

    CHECK(fake.value("action", {std::string("announcements"), std::string("copy"), std::string("say"),
                                std::string("off"), std::string("say")}).boolean("ok"));
    fake.command("/itemroll", "1000 " + tag);
    CHECK(fake.sent_commands.size() == 4);
    CHECK(fake.model().at("announcement").string("message") ==
          "Loot roll open for Greaves of the Vale. Use /random 1000. Highest roll wins.");
    fake.shutdown();
}

} // namespace

int main() {
    try {
        commands_roll_packets_and_ui();
        lean_tracker_views();
        reserved_dice_command();
        zone_and_capability_changes();
        preferences();
        loot_ledger_survives_relog();
        announcement_settings_and_delivery();
        optional_winner_announcements();
        optional_countdown_and_close();
        optional_late_rolls();
        linked_announcement_delivery();
        incoming_participant_round();
        conditional_incoming_views();
        incoming_host_withdrawal();
        group_roll_chat();
        numbered_incoming_round();
        referenced_incoming_round();
        repeated_reference_withdrawal();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Dicewatch host ABI tests passed.\n";
    return EXIT_SUCCESS;
}
