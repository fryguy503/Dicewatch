# Dicewatch

Dicewatch is a Hailstone add-on for running and joining loot rolls on EQEmu servers that use the standard RoF2 protocol. Keep several items open at once, each with its own range, timer, standings, and result.

## Install

In **Add-ons** on Hailstone's login screen, enter `fryguy503/Dicewatch` as the source. If you installed Dicewatch from that source already, use **Add-ons** to check for updates. Dicewatch requires Hailstone 0.7.2-beta or later and ships for Windows x64, Linux x64, and macOS arm64. Open it with `/dice` or `/dicewatch`, or from the in-game Plugins menu.

Servers that enforce an add-on allowlist must permit Dicewatch. Hailstone's normal native add-on approval applies.

## Run loot rolls

Select **New round** in Dicewatch or type `/itemroll` followed by a range and a linked item or note. Insert an item link from the game as you would when chatting. Notes can contain spaces.

| Command to start the round | Accepted roll in stock Hailstone |
| --- | --- |
| `/itemroll 500 <item link>` | `/random 500` gives a 0–500 roll |
| `/itemroll 200-1000 <item link>` | `/random 200 1000` gives a 200–1000 roll |
| `/itemroll 2500 Random Note` | `/random 2500` gives a 0–2500 roll for **Random Note** |

Dicewatch opens one round per exact pair of bounds. A 0–1000 round and a 200–1000 round can run together. Let players know which roll to use. Dicewatch receives the same nearby server replies as Hailstone, including Bastion's rolls with its custom chat wording.

- **Ranked** shows eligible rolls and tied leaders. **Roll log** shows every recorded roll and marks duplicates or replaced rolls. **Both** shows the two views together.
- **Mini** keeps the selected item, current leader, and round controls in a compact window. Switch items without interrupting the other rounds.
- **End** closes the selected round. **Auto end** accepts a preset or a custom number of seconds. Set the timer to zero to keep a round open until you end it.
- **Settings → Round defaults** sets the timer, winning order, and which roll counts when a player rolls more than once. Each new round starts with those defaults unless you override them in the form.
- **Ledger** shows the latest 200 completed rounds for this character across play sessions. View and round defaults are saved per character.

### Review late rolls

Under **Settings → Round defaults**, check **Record late rolls for 30s** and choose **Save defaults**. This starts off for every character, including after an upgrade. It works independently of chat announcements.

For 30 seconds after a manual end or timeout, matching rolls appear as **Late** in **Roll log** and the **Ledger** log. They never replace an earlier roll, enter the rankings, change a winner or tie, or appear as a counted roll in chat or the Discord summary. Late rows have no **Award** shortcut. You can still enter a recipient by name in the ledger.

Dicewatch matches server replies by roll range. Only rounds still in the tracker can collect late rolls. Reusing the range starts a fresh round. Dicewatch skips late logging while another announced roll is using those bounds.

## Join announced rolls

When you receive a Dicewatch opening announcement, **Incoming rolls** shows the item, organizer, range, and any timer. Several announced items can share the window. **Mini** collapses the panel and keeps its entries available. Select a linked item name to open Hailstone's Item Display, including any augments in the original link. Announcements with a plain item name show a plain label.

- Select **×** beside **Mini** to hide Incoming rolls until the next roll is announced. Closing the window leaves your rolls and the organizer's timers unchanged.
- **Roll** sends the game's `/random` for those bounds once. The button locks when you click it, and Dicewatch displays your result when the server reply arrives.
- Incoming rolls calculates standings from the server roll replies your client receives nearby. Your result is green when leading in those standings, red when behind, amber when tied, and gray after you pass. When the organizer announces the final result, it replaces the nearby standings.
- After rolling, select **Pass** while the round is open. The organizer's Dicewatch confirms the withdrawal and updates the standings. Your original number stays visible.

For one-click **Roll** and **Pass** on current announcements, enable **Auto-send** for round openings and use Dicewatch 0.3.3 or later on both organizer and participant clients. Current Dicewatch also recognizes announcements from older organizers. Players on older versions can enter the announced `/random` command manually. Use different bounds for simultaneous rolls, including rounds run by different organizers, because the server's roll replies identify the roller and bounds.

## Loot Ledger

Select a round card in **Ledger** to see its results and award. Use the session filter and page controls to find older rounds.

Right-click a player in the standings or roll log of an ended round and choose **Award** to record them as the recipient. This works in the tracker and in **Ledger**. To enter a different recipient by name or clear an award, open the round in **Ledger** and use **Save** or **Clear**. The ledger displays the award alongside the original roll result.

Choose **Discord summary**, select a play session, and copy the text from the report using your usual Select All and Copy shortcuts. Paste each page into Discord in order. The summary identifies the roll winner or tie, the recorded recipient, and items still awaiting an award.

Dicewatch saves finished rounds when they close manually or by timer. Open rounds belong to the active play session. Older records are retained on disk when they fall outside the 200-round display limit.

## Announcements

Open **Settings → Announcements** to choose what happens when a round opens and when you save an award. Each event has its own mode and channel. Both default to **Off** and are saved per character.

- **Auto-send** submits the announcement to Raid say, Group, Guild, or Say. For rounds started with a linked item, it includes the clickable item link when the tag passes validation and fits in chat. The selected channel must be available and the server must grant Dicewatch `chat` permission.
- **Copy** places the message on your clipboard when the event happens. Copied messages use the item name because Hailstone strips game link delimiters from pasted text. If system clipboard access is unavailable, Dicewatch shows selectable text in the window.
- **Off** leaves the event quiet.

Round announcements include the item or label, exact `/random` command, winning rule, and timer when set at opening. Two options apply to rounds opened with **Auto-send**. Choose **Save announcements** after changing them.

- **Announce 20s, 10s and close** starts off. Turn it on for reminders such as `[Noctivagant Blade] (/random 200 1000) closes in 20s` and the same call at 10 seconds. Each reminder uses the opening channel and the actual time left. A short timer skips thresholds already covered by the opening or a timer change. Ending a round manually also sends a close.
- **Announce winner when roll closes** keeps its existing setting and defaults to on. With both options on, a single closing line includes the result. Turn off the winner and leave the countdown on for a simple `Loot roll closed for Noctivagant Blade (/random 200 1000).` Participants keep their nearby standings.

With both options off, participants' Incoming rolls follow the announced timer. An early end or an untimed round can stay open on their screens until a newer announcement for those bounds or the notice expires.

An award announcement follows a successful recipient change on a completed round in the current session. It shows the awarded player's counted roll when they have one.

## Permissions and data

Dicewatch needs `read` to identify the active character, `commands` to register `/dicewatch`, `/dice`, and `/itemroll` and use Hailstone's roll and item link actions, and `ui` for the panels. The `packets` capability lets it observe validated RoF2 zone roll replies and Dicewatch messages carried in chat. The add-on leaves those packets intact. The organizer's tracker counts server roll replies. Dicewatch stores finished round data and award names locally in the character's Dicewatch configuration directory. The Discord summary is plain text that you can copy and share.

The `chat` capability is used for Auto-send and for pass requests and replies. Pass requests and denials travel by tell. The organizer confirms successful withdrawals on the announcement channel so other participants can update their nearby standings. If the selected destination is unavailable or chat permission is restricted, the announcement remains available to copy from Dicewatch.

The add-on limits the number of tracked ranges, stored rolls, and history entries. The panel reports when a round's log reaches its limit. Item-link labels and notes are treated as data.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix build/stage
```

Release builds use the vendored ABI 3 headers. Dicewatch draws both panels through Hailstone's Lua interface (`hs.Plugin` and `hs.UI.chat.Link`), so the same binaries work on ABI 4 clients. To build and run the host tests against a newer SDK, add `-DHAILSTONE_SDK_DIR=/path/to/hailstone/sdk` to the configure command. Install layout and package checks run in GitHub Actions. See the MIT licenses in this repository and each package for terms.
