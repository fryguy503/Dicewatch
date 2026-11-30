-- SPDX-License-Identifier: MIT
local root = assert(arg[1], "Pass the Dicewatch source folder")
local checks = 0
local function check(value, message)
  checks = checks + 1
  assert(value, message)
end

local function fixture(pack, modern_bridge)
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
    Begin = function(name) state.visible[name] = true; return false end, End = noop,
  }
  local plugin = {
    state = function()
      state.old = state.old + 1
      return { open = state.mask & 1 ~= 0 }
    end,
    action = function(action, known)
      check(action == "incoming", "Unexpected action in an idle callback")
      state.incoming[#state.incoming + 1] = known
      if modern_bridge and known == state.incoming_revision then return false end
      return { revision = 1, content_revision = modern_bridge and state.incoming_revision or nil,
        rounds = state.mask & 2 ~= 0 and {{ open = false }} or {} }
    end,
  }
  if modern_bridge then
    plugin.view_flags = function()
      state.flags = state.flags + 1
      return state.mask
    end
    plugin.view_state = function(known, panel, ranked, log)
      state.models[#state.models + 1] = known
      check(panel == "round" and ranked == 1 and log == 1, "Unexpected initial model request")
      if known == state.revision then return false end
      return { open = state.mask & 1 ~= 0, revision = state.revision, selected = 0 }
    end
  end
  local hs = { Plugin = function(name)
    check(name == "dicewatch", "Unexpected plug-in name")
    state.lookups = state.lookups + 1
    return state.ready and plugin or nil
  end }
  assert(loadfile(root .. "/ui/" .. pack .. "/dicewatch.lua", "t", setmetatable({ ui = ui, hs = hs }, { __index = _G })))()
  function state.frame(time)
    state.now, state.visible = time, {}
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
end

print("Dicewatch UI PASS " .. checks .. " checks")
