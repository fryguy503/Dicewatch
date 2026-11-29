#pragma once

#include "announcements.hpp"

namespace dicewatch {

inline constexpr std::uint16_t channel_message_opcode = 0x2b2d;
inline constexpr std::uint32_t tell_channel = 7;

struct ChannelMessageView {
    std::string_view sender;
    std::string_view target;
    std::string_view body;
    std::uint32_t channel;
};

// The views keep borrowing the caller's inbound RoF2 packet payload.
[[nodiscard]] std::optional<ChannelMessageView> decode_channel_message(const std::uint8_t* data, std::size_t size);
[[nodiscard]] std::optional<AnnouncementChannel> notice_channel(std::uint32_t channel);
[[nodiscard]] bool valid_chat_player(std::string_view name);

struct IncomingOpening {
    std::string token;
    RoundSpec spec;
    WinnerOrder order;
    int duration_seconds;
};

// Use one chat line so observers receive the exact same item link and token.
[[nodiscard]] AnnouncementText incoming_opening_announcement(const Round& round, std::string_view token);
// A successful parse with an empty token is an opening notice from older Dicewatch.
[[nodiscard]] std::optional<IncomingOpening> parse_incoming_opening(std::string_view body);

struct IncomingUpdate {
    std::string token;
    std::uint64_t revision;
    int seconds;       // -1 means no timer, 0 means closed.
    int leader_value;  // -1 means no eligible rolls.
    std::string leader;  // May be empty if the name cannot be sent safely.
    bool tied;
};

[[nodiscard]] std::optional<std::string> incoming_update_text(const IncomingUpdate& update);
[[nodiscard]] std::optional<IncomingUpdate> parse_incoming_update(std::string_view body);

enum class IncomingPassKind { Request, Accepted, Denied };

struct IncomingPass {
    std::string token;
    IncomingPassKind kind;
};

struct IncomingPassReply {
    IncomingPass pass;
    std::string recipient;
};

[[nodiscard]] std::optional<std::string> incoming_pass_command(std::string_view recipient, const IncomingPass& pass);
[[nodiscard]] std::optional<IncomingPass> parse_incoming_pass(std::string_view body);
// Acknowledgments use the announcement channel so one organizer can handle a full raid's responses.
[[nodiscard]] std::optional<std::string> incoming_pass_reply_text(std::string_view recipient, const IncomingPass& pass);
[[nodiscard]] std::optional<IncomingPassReply> parse_incoming_pass_reply(std::string_view body);

} // namespace dicewatch
