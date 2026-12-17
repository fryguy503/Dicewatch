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
    std::uint64_t round_number = 0;
    DuplicatePolicy duplicates = DuplicatePolicy::First;
    bool referenced = false;
};

[[nodiscard]] AnnouncementText referenced_opening_announcement(const Round& round);
// A numbered announcement gives participants a readable reference for later messages.
[[nodiscard]] AnnouncementText numbered_opening_announcement(const Round& round, std::uint64_t round_number);
// Legacy DW1 announcements remain readable by the incoming-roll tracker.
[[nodiscard]] AnnouncementText incoming_opening_announcement(const Round& round, std::string_view token);
[[nodiscard]] std::optional<IncomingOpening> parse_incoming_opening(std::string_view body);

enum class RoundNoticeKind { Timer, Closed, ClosedOnly, Withdrawn, PassRequest, PassDenied };

struct RoundNotice {
    RoundNoticeKind kind;
    std::uint64_t round_number;
    int seconds = -1;       // Timer only. -1 removes the time limit.
    int leader_value = -1;  // Closed only. -1 means no eligible rolls.
    std::string player{};   // Optional winner, or required for Withdrawn.
    bool tied = false;      // Closed only.
};

[[nodiscard]] std::optional<std::string> round_notice_text(const RoundNotice& notice);
[[nodiscard]] std::optional<RoundNotice> parse_round_notice(std::string_view body);

struct RollReference {
    Range range;
    std::string label;

    bool operator==(const RollReference& other) const { return range == other.range && label == other.label; }
};

struct ReferencedNotice {
    RoundNoticeKind kind;
    RollReference reference;
    int seconds = -1;
    int leader_value = -1;
    std::string player{};
    bool tied = false;
    int roll_value = -1;
};

[[nodiscard]] RollReference roll_reference(const RoundSpec& spec);
// Reminders are informational. Only an explicit timer change resets a participant's deadline.
[[nodiscard]] std::optional<std::string> countdown_text(const RollReference& reference, int seconds);
[[nodiscard]] std::optional<std::string> referenced_notice_text(const ReferencedNotice& notice);
[[nodiscard]] std::optional<ReferencedNotice> parse_referenced_notice(std::string_view body);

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
