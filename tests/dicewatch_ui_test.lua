-- SPDX-License-Identifier: MIT
local root = assert(arg[1], "Pass the Dicewatch source folder")
local winner = "Announce winner when roll closes"
local countdown = "Announce 20s, 10s and close"
local late = "Record late rolls for 30s"
local checks = 0
local function check(value, message)
  checks = checks + 1
  assert(value, message)
end

local function fixture(pack, modern_bridge, render)
  local windows = {}
  local state = { now = 0, mask = 0, revision = 10, incoming_revision = 20, ready = true,
    lookups = 0, flags = 0, old = 0, models = {}, incoming = {}, visible = {} }
  local function noop() end
  local io = { width = 1280, height = 720, uiScale = 1 }
  local tokens = setmetatable({}, { __index = function(_, key) return key end })
  local ui = {
    Col = tokens, StyleVar = tokens,
    WindowFlags = { NoTitleBar = 1, AlwaysAutoResize = 2, NoFocusOnAppearing = 4 },
    Cond = { Always = 1, FirstUseEver = 2 },
    window = function(name, draw) windows[name] = draw end,
    GetTime = function() return state.now end, GetIO = function() return io end,
    FindWindowRect = noop, SetNextWindowSize = noop, SetNextWindowPos = noop, SetNextWindowBgAlpha = noop,
    PushStyleColors = function() return 0 end, PopStyleColor = noop, PushStyleVar = noop, PopStyleVar = noop,
    Begin = function(name) state.visible[name] = true; return render end, End = noop,
  }
  if render then
    state.announcements = { start_mode = "send", start_channel = "group", award_mode = "send", award_channel = "say" }
    state.defaults = { duplicate = "best", order = "low", duration = 30 }
    state.saves = {}
    ui.InputTextFlags = tokens
    ui.InputText = function(_, value) return value end
    ui.DrawText = function(_, _, _, _, _, _, text) state.drawn[text] = true end
    ui.BeginPopupContextItem = function(id) state.popups[#state.popups + 1] = id end
    ui.GetContentRegionAvail = function() return 480 end
    ui.ButtonFlags = { EnableNav = 4 }
    ui.InvisibleButton = function(label) return label == state.click end
    ui.GetCursorScreenPos = function() return 0, 0 end
    ui.GetCursorPos = ui.GetCursorScreenPos
    ui.CalcTextSize = function(text) return #text * 8, 16 end
    ui.BeginDisabled = function() state.disabled = true end
    ui.EndDisabled = function() state.disabled = false end
    ui.Button = function(label)
      state.buttons[label] = true
      return state.click == label and not state.disabled
    end
    ui.Checkbox = function(label, value)
      state.checkboxes[label] = value
      if state.toggle == label then return not value end
      return value
    end
    setmetatable(ui, { __index = function() return noop end })
  end
  local plugin = {
    state = function()
      state.old = state.old + 1
      return { open = state.mask & 1 ~= 0 }
    end,
    action = function(action, known, ...)
      if render and action == "announcements" then
        local values = table.pack(known, ...)
        state.saves[#state.saves + 1] = values
        state.announcements.announce_winner, state.announcements.announce_countdown = values[5], values[6]
        state.revision = state.revision + 1
        return { ok = true, message = "Announcement settings saved." }
      elseif render and action == "defaults" then
        state.saved_defaults = table.pack(known, ...)
        state.defaults.record_late = state.saved_defaults[4]
        state.revision = state.revision + 1
        return
      end
      check(action == "incoming", "Unexpected action in an idle callback")
      state.incoming[#state.incoming + 1] = known
      if modern_bridge and known == state.incoming_revision then return false end
      return { revision = state.opening or 1, content_revision = modern_bridge and state.incoming_revision or nil,
        rounds = state.mask & 2 ~= 0 and {state.notice or { open = false }} or {} }
    end,
  }
  if modern_bridge then
    plugin.view_flags = function()
      state.flags = state.flags + 1
      return state.mask
    end
    plugin.view_state = function(known, panel, ranked, log)
      state.models[#state.models + 1] = known
      check((panel == "round" or render and panel == "settings") and ranked == 1 and log == 1,
        "Unexpected model request")
      if known == state.revision then return false end
      return { open = state.mask & 1 ~= 0, revision = state.revision, selected = 0,
        announcements = state.announcements, ready = state.ready, defaults = state.defaults,
        current = state.current, view = state.view }
    end
  end
  local hs = { UI = { chat = { Link = function(slot, message, data)
    state.link = { slot, message, data }
  end } }, Plugin = function(name)
    check(name == "dicewatch", "Unexpected plug-in name")
    state.lookups = state.lookups + 1
    return state.ready and plugin or nil
  end }
  assert(loadfile(root .. "/ui/" .. pack .. "/dicewatch.lua", "t", setmetatable({ ui = ui, hs = hs }, { __index = _G })))()
  function state.frame(time)
    state.now, state.visible, state.buttons = time, {}, {}
    state.checkboxes, state.drawn, state.popups = {}, {}, {}
    windows["Dicewatch Incoming Rolls"]()
    windows.Dicewatch()
  end
  return state
end

local function both_visible(state)
  return state.visible.Dicewatch and state.visible["Dicewatch Incoming Rolls"]
end

for _, pack in ipairs({"modern", "gamepad"}) do
  local view = fixture(pack, true)
  for frame = 0, 24 do view.frame(frame * 0.02) end
  check(view.lookups == 1 and view.flags >= 4 and view.flags <= 6, "Idle callbacks did not share the cached bridge/flags")
  check(view.old == 0 and #view.models == 0 and #view.incoming == 0, "An idle window requested a hidden snapshot")

  view.mask = 3
  view.frame(1)
  check(both_visible(view) and view.models[1] == 0 and view.incoming[1] == 0, "Fresh windows missed their first snapshot")
  view.frame(1.01)
  check(both_visible(view) and #view.models == 1 and #view.incoming == 1, "Two close frames repeated the full window reads")
  view.frame(1.25)
  check(both_visible(view) and view.models[2] == 10 and view.incoming[2] == 20, "An unchanged response cleared a cached window")

  view.mask = 0
  view.frame(1.5)
  check(next(view.visible) == nil and #view.models == 2 and #view.incoming == 2, "Hidden callbacks continued reading active snapshots")
  view.mask = 3
  view.frame(2)
  check(both_visible(view) and view.models[3] == 0 and view.incoming[3] == 0, "Reopening reused a retired snapshot")
  check(view.old == 0, "Lean path unexpectedly entered the old state API")

  local legacy = fixture(pack, false)
  legacy.ready = false
  legacy.frame(0)
  check(next(legacy.visible) == nil and legacy.old == 0, "Missing plug-in left a visible window")
  legacy.ready, legacy.mask = true, 3
  legacy.frame(1)
  legacy.frame(1.25)
  check(both_visible(legacy) and legacy.old == 2 and #legacy.incoming == 2, "An older plug-in lost its state fallback")
  check(legacy.lookups == 2, "Legacy paths did not reuse the discovered plug-in")

  local popup = fixture(pack, true, true)
  local window = "Dicewatch Incoming Rolls"
  popup.mask = 2
  popup.notice = { id = 1, label = "Trophy", item_tag = "", host = "Wren", channel = "Group",
    low = 0, high = 500, time_left = 30, value = -1, highest = -1, open = true, state = "ready",
    can_roll = true, status = "" }
  popup.click = "×##close"
  popup.frame(1)
  check(popup.buttons.Roll and popup.buttons[popup.click], "Incoming rolls lacked a close button")
  popup.click = nil
  popup.frame(1.01)
  check(not popup.visible[window], "Closing incoming rolls left the window visible")
  popup.incoming_revision = popup.incoming_revision + 1
  popup.frame(1.25)
  check(not popup.visible[window] and popup.incoming[2] == 20, "A content update reopened a dismissed window")
  popup.opening, popup.incoming_revision, popup.click = 2, 22, "Mini"
  popup.frame(1.5)
  popup.click = "×##close"
  popup.frame(1.55)
  check(popup.buttons["Incoming (1)"] and not popup.buttons.Roll, "New opening did not allow Mini")
  popup.click = nil
  popup.frame(1.75)
  check(not popup.visible[window], "Mini could not be dismissed")
  popup.opening, popup.incoming_revision = 3, 23
  popup.frame(2)
  check(popup.buttons.Mini and popup.buttons.Roll, "A new roll did not reopen the expanded window")

  popup.notice.item_tag = "test-item-tag"
  popup.click = "##item"
  popup.frame(2.01)
  check(popup.link and popup.link[1] == 1 and popup.link[2] == 27 and popup.link[3] == popup.notice.item_tag,
    "An incoming item did not open through hs.UI.chat.Link")

  local settings = fixture(pack, true, true)
  settings.mask, settings.click = 1, "Settings"
  settings.frame(1)
  check(settings.checkboxes[winner] == true and settings.checkboxes[countdown] == false,
    "Older settings must default the winner on and the countdown off")
  settings.click = "Save announcements"
  settings.frame(1.25)
  check(#settings.saves == 0, "Unchanged winner setting enabled Save")
  settings.toggle = winner
  settings.frame(1.5)
  local saved = settings.saves[1]
  check(saved and saved.n == 6 and saved[1] == "send" and saved[2] == "group" and
    saved[3] == "send" and saved[4] == "say" and saved[5] == false and saved[6] == false,
    "Turning off the winner announcement did not save false with the other settings intact")
  settings.toggle, settings.click = nil, "Settings"
  settings.frame(1.75)
  check(settings.checkboxes[winner] == false, "Turning off the winner announcement was lost when reopening Settings")
  settings.toggle, settings.click = countdown, "Save announcements"
  settings.frame(2)
  check(settings.saves[2] and settings.saves[2][5] == false and settings.saves[2][6] == true,
    "Turning on the countdown did not preserve the disabled winner announcement")
  settings.toggle, settings.click = nil, "Settings"
  settings.frame(2.25)
  check(settings.checkboxes[countdown] == true, "Reopening Settings lost the countdown")
  settings.toggle, settings.click = winner, "Save announcements"
  settings.frame(2.5)
  check(settings.saves[3] and settings.saves[3][5] == true and settings.saves[3][6] == true,
    "Turning on the winner announcement did not preserve the countdown")
  settings.toggle, settings.click = nil, "Round defaults##settings"
  settings.frame(2.75)
  check(settings.checkboxes[late] == false, "Late roll recording must default to off")
  settings.toggle, settings.click = late, "Save defaults"
  settings.frame(3)
  local defaults = settings.saved_defaults
  check(defaults and defaults.n == 4 and defaults[1] == "best" and defaults[2] == "low" and
    defaults[3] == 30 and defaults[4] == true, "Saving late rolls lost the other defaults")
  settings.toggle, settings.click = nil, "Settings"
  settings.frame(3.25)
  check(settings.checkboxes[late] == true, "Reopening Settings lost the late roll preference")
  settings.toggle, settings.click = late, "Save defaults"
  settings.frame(3.5)
  check(settings.saved_defaults[4] == false, "Could not turn off late roll recording")

  local log = fixture(pack, true, true)
  log.mask, log.view = 1, "log"
  log.current = { closed = true, key = "crown", status = "Ended", label = "Crown", low = 0, high = 500,
    total = 1, counted = 1, log_total = 1, log_page = 1, log = {{player = "Wren", value = 351, status = "Counted"}} }
  log.frame(1)
  local original = log.popups[1]
  log.revision = log.revision + 1
  log.current.total, log.current.log_total = 2, 2
  log.current.log = {{player = "Trust", value = 460, status = "Late"}, {player = "Wren", value = 351, status = "Counted"}}
  log.frame(1.25)
  check(log.drawn.Late and original and #log.popups == 1 and log.popups[1] == original,
    "Late rolls must be labeled, offer no award action, and leave the original award menu in place")
end

print("Dicewatch UI PASS " .. checks .. " checks")
