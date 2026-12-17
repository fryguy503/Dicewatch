-- SPDX-License-Identifier: MIT

local views = { { "ranked", "Ranked" }, { "log", "Roll log" }, { "both", "Both" } }
local duplicates = { { "first", "First roll" }, { "best", "Best roll" }, { "last", "Last roll" } }
local orders = { { "high", "Highest roll" }, { "low", "Lowest roll" } }
local ranges = {
  { "100", "0–100" }, { "500", "0–500" }, { "1000", "0–1000" }, { "5000", "0–5000" }, { "custom", "Custom" },
}
local announcement_modes = { { "off", "Off" }, { "copy", "Copy" }, { "send", "Auto-send" } }
local announcement_channels = { { "raid", "Raid say" }, { "group", "Group" }, { "guild", "Guild" }, { "say", "Say" } }
local chat_commands = { raid = "/rs", group = "/g", guild = "/gu", say = "/say" }
local settings_tabs = { { "announce", "Announcements" }, { "defaults", "Round defaults" } }
local timer_presets = { 0, 10, 30, 60 }
local page_size = 8
local empty = {}

local panel = "round"
local draft, active_id, pending_start
local timer_edit, timer_text
local pages = { ranked = 1, log = 1 }
local snapshot, refresh_at = nil, 0
local snapshot_panel, snapshot_ranked, snapshot_log
local refresh_snapshot = false
local ledger = { filter = "", view = "ranked", pages = { ranked = 1, log = 1 }, refresh_at = 0 }
local discord = { page = 1 }
local settings_tab = "announce"
local announcement_draft, announcement_feedback
local award_feedback
local notice_view
local incoming = { refresh_at = 0, mini = false }
local bridge, flags
local flags_at, lean = 0, nil

local function view_bridge(now)
  if now >= flags_at or now + 0.1 < flags_at then
    flags_at = now + 0.1
    if not bridge then
      local find = hs and hs.Plugin
      local plugin = type(find) == "function" and find("dicewatch")
      if plugin then
        -- The host's bound methods dispatch to the current owner on every call.
        bridge = { action = plugin.action, state = plugin.state, ledger = plugin.ledger,
          raid_summary = plugin.raid_summary, view_flags = plugin.view_flags, view_state = plugin.view_state }
      end
    end
    if bridge and lean ~= false then
      local value = bridge.view_flags and bridge.view_flags()
      if math.type(value) == "integer" then
        flags, lean = value, true
      elseif lean then
        bridge, flags, lean = nil, nil, nil
      else
        flags, lean = nil, false
      end
    end
  end
  return bridge, flags
end

local function act(plugin, ...)
  refresh_at, flags_at, refresh_snapshot = 0, 0, true
  return plugin.action(...)
end

local function tint(color, text)
  ui.TextColored(color[1], color[2], color[3], 1, text)
end

local function wrap_tint(color, text)
  ui.PushTextWrapPos(0)
  tint(color, text)
  ui.PopTextWrapPos()
end

local function rgb(hex)
  return { (hex >> 16 & 255) / 255, (hex >> 8 & 255) / 255, (hex & 255) / 255 }
end

local background, title, control = rgb(0x1e1e23), rgb(0x27262d), rgb(0x2a2930)
local border, rule, hover = rgb(0x46424b), rgb(0x35333b), rgb(0x37353d)
local ink, muted, accent = rgb(0xf0ece6), rgb(0xb2a8b4), rgb(0xf3ce81)
local emphasis, amber, dark_ink = rgb(0x362e22), rgb(0xebc982), rgb(0x2c210f)
local good, warning = rgb(0xa1d9b2), rgb(0xf4a596)
local halo, amber_hover = rgb(0x493d2a), rgb(0xf5d899)
local col = ui.Col

local function color_list(entries)
  local list = {}
  for id, color in pairs(entries) do
    list[#list + 1] = id
    list[#list + 1] = color[1]
    list[#list + 1] = color[2]
    list[#list + 1] = color[3]
    list[#list + 1] = color[4] or 1
  end
  return list
end

local window_colors = color_list({
  [col.WindowBg] = background, [col.ChildBg] = background, [col.PopupBg] = title,
  [col.Text] = ink, [col.TextDisabled] = muted, [col.Border] = border, [col.Separator] = rule,
  [col.FrameBg] = control, [col.FrameBgHovered] = hover, [col.FrameBgActive] = emphasis,
  [col.Button] = control, [col.ButtonHovered] = hover, [col.ButtonActive] = emphasis,
  [col.Header] = emphasis, [col.HeaderHovered] = hover, [col.HeaderActive] = halo,
  [col.NavCursor] = accent,
})
local selected_colors = color_list({
  [col.Text] = accent, [col.Button] = emphasis, [col.ButtonHovered] = halo,
  [col.ButtonActive] = halo, [col.Border] = accent,
})
local primary_colors = color_list({
  [col.Text] = dark_ink, [col.Button] = amber, [col.ButtonHovered] = amber_hover,
  [col.ButtonActive] = accent, [col.Border] = amber,
})
local flat_colors = color_list({ [col.Button] = {0, 0, 0, 0}, [col.Border] = {0, 0, 0, 0} })

local function rectangle(x, y, width, height, shade, radius)
  ui.DrawRectFilled(x, y, x + width, y + height, shade[1], shade[2], shade[3], 1, radius or 0)
end

local function draw_text(x, y, shade, text)
  ui.DrawText(x, y, shade[1], shade[2], shade[3], 1, text)
end

local function clipped_text(x, y, width, line, shade, text)
  if width <= 0 then return end
  local dots = ui.CalcTextSize("…")
  if ui.CalcTextSize(text) <= width then
    draw_text(x, y, shade, text)
  elseif width > dots + 3 then
    ui.PushClipRect(x, y, x + width - dots, y + line, true)
    draw_text(x, y, shade, text)
    ui.PopClipRect()
    draw_text(x + width - dots, y, shade, "…")
  end
end

local function window_style(scale)
  local count = ui.PushStyleColors(window_colors)
  ui.PushStyleVar(ui.StyleVar.Alpha, 1)
  ui.PushStyleVar(ui.StyleVar.WindowPadding, 11 * scale, 9 * scale)
  ui.PushStyleVar(ui.StyleVar.WindowBorderSize, 1)
  ui.PushStyleVar(ui.StyleVar.WindowRounding, 7 * scale)
  ui.PushStyleVar(ui.StyleVar.FrameBorderSize, 1)
  ui.PushStyleVar(ui.StyleVar.FrameRounding, 4 * scale)
  ui.PushStyleVar(ui.StyleVar.FramePadding, 7 * scale, 4 * scale)
  ui.PushStyleVar(ui.StyleVar.ItemSpacing, 6 * scale, 4 * scale)
  ui.SetNextWindowBgAlpha(1)
  return count
end

local function draw_title(x, y, width, height, line, scale)
  rectangle(x, y, width, height, title, 4 * scale)
  local die, icon_x, icon_y = 13 * scale, x + 7 * scale, y + (height - 13 * scale) / 2
  ui.DrawRect(icon_x, icon_y, icon_x + die, icon_y + die, accent[1], accent[2], accent[3], 1, 3 * scale, scale)
  for i = 1, 3 do
    rectangle(icon_x + (1 + 3 * i) * scale, icon_y + (10 - 3 * (i - 1)) * scale,
      1.5 * scale, 1.5 * scale, accent, scale)
  end
  draw_text(icon_x + die + 6 * scale, y + (height - line) / 2, ink, "Dicewatch")
end

local function styled_button(label, width, height, colors)
  local count = ui.PushStyleColors(colors)
  local clicked = ui.Button(label, width, height)
  ui.PopStyleColor(count)
  return clicked
end

local function action_button(label, enabled, colors)
  if not enabled then ui.BeginDisabled() end
  local pressed
  if colors then pressed = styled_button(label, 0, 0, colors) else pressed = ui.Button(label) end
  if not enabled then ui.EndDisabled() end
  return enabled and pressed
end

local function basic_combo(id, current, choices, width)
  local preview = tostring(current or "")
  for _, choice in ipairs(choices) do
    if choice[1] == current then
      preview = choice[2]
      break
    end
  end
  ui.SetNextItemWidth(width)
  if ui.BeginCombo(id, preview) then
    for _, choice in ipairs(choices) do
      local label = choice[2]:gsub("#", "＃") .. "##" .. choice[1]
      if ui.Selectable(label, current == choice[1]) then current = choice[1] end
    end
    ui.EndCombo()
  end
  return current
end

local function setting_buttons(id, current, choices, scale)
  local picked = current
  for index, choice in ipairs(choices) do
    if index > 1 then ui.SameLine(0, 4 * scale) end
    local label = choice[2] .. "##" .. id
    local width = ui.CalcTextSize(choice[2]) + 16 * scale
    local clicked
    if choice[1] == current then clicked = styled_button(label, width, 0, selected_colors)
    else clicked = ui.Button(label, width) end
    if clicked then picked = choice[1] end
  end
  return picked
end

local function time_text(seconds)
  seconds = math.max(0, seconds or 0)
  return string.format("%02d:%02d", seconds // 60, seconds % 60)
end

local function range_text(round)
  if not round.ui_range then round.ui_range = string.format("%d–%d", round.low, round.high) end
  return round.ui_range
end

local function seconds_input(id, text, width)
  ui.SetNextItemWidth(width)
  return ui.InputText(id, text, 5, ui.InputTextFlags.CharsDecimal)
end

local function duration_of(text)
  local seconds = tonumber(text)
  if seconds and seconds == math.floor(seconds) and seconds >= 0 and seconds <= 3600 then
    return seconds
  end
end

local function round_draft(defaults)
  return {
    label = "", range = "100", range_choice = "100",
    duplicate = defaults.duplicate or "first", order = defaults.order or "high",
    duration = tostring(defaults.duration or 0),
    record_late = defaults.record_late == true,
  }
end

local function open_form(kind, defaults)
  panel, draft = kind, round_draft(defaults)
end

local function open_settings(state)
  local saved = state.announcements or {}
  panel, pending_start = "settings", nil
  draft = round_draft(state.defaults or {})
  announcement_draft = {
    start_mode = saved.start_mode or "off", start_channel = saved.start_channel or "raid",
    award_mode = saved.award_mode or "off", award_channel = saved.award_channel or "raid",
    announce_winner = saved.announce_winner ~= false,
    announce_countdown = saved.announce_countdown == true,
  }
  announcement_feedback = nil
end

local function open_ledger(key)
  panel, ledger.refresh_at, pending_start = "ledger", 0, nil
  if key then ledger.key, ledger.filter = key, "" end
end

local function card_rounds(state)
  if state.ui_cards then return state.ui_cards end
  local rounds = {}
  for _, round in ipairs(state.rounds or empty) do
    if not round.closed or round.id == state.selected then rounds[#rounds + 1] = round end
  end
  state.ui_cards = rounds
  return rounds
end

local function round_picker(plugin, state, width)
  local selected = state.current
  ui.SetNextItemWidth(width)
  local preview = "Select a round"
  if selected then
    if not selected.ui_picker then selected.ui_picker = range_text(selected) .. " · " .. selected.label end
    preview = selected.ui_picker
  end
  if ui.BeginCombo("##active-round", preview) then
    for _, round in ipairs(card_rounds(state)) do
      if not round.ui_option then
        local label = tostring(round.label or ""):gsub("#", "＃")
        local detail = round.closed and round.status or round.remaining >= 0 and time_text(round.remaining) or "Rolling"
        round.ui_option = string.format("%s · %s · %s##round%d", range_text(round), label, detail, round.id)
      end
      if ui.Selectable(round.ui_option, round.id == state.selected) and round.id ~= state.selected then
        act(plugin, "select", round.id)
      end
    end
    ui.EndCombo()
  end
end

local function title_bar(plugin, state, scale, compact)
  local width = ui.GetContentRegionAvail()
  local gap = 6 * scale
  local brand = 94 * scale
  local nav_width = compact and 96 * scale or 220 * scale
  local picker = width - brand - nav_width - 2 * gap
  local inline_picker = compact and picker >= 92 * scale
  local nav_on_row = width >= brand + nav_width + gap
  local x, y = ui.GetCursorScreenPos()
  local _, line = ui.CalcTextSize("Dicewatch")
  local height = math.max(29 * scale, line + 8 * scale)
  draw_title(x, y, width, height, line, scale)
  ui.Dummy(inline_picker and brand or (nav_on_row and width - nav_width - gap or width), height)
  if inline_picker then
    ui.SameLine(0, gap)
    round_picker(plugin, state, picker)
  end
  if nav_on_row then ui.SameLine(0, gap) end
  if not compact then
    if styled_button("Ledger", 62 * scale, height, flat_colors) then open_ledger() end
    ui.SameLine(0, gap)
    if styled_button("Settings", 69 * scale, height, flat_colors) then open_settings(state) end
    ui.SameLine(0, gap)
  end
  if ui.Button(compact and "Expand" or "Mini", (compact and 62 or 42) * scale, height) then
    act(plugin, "layout", state.view, not state.mini)
    panel = "round"
  end
  ui.SameLine(0, gap)
  if styled_button("×##close", 25 * scale, height, flat_colors) then act(plugin, "hide") end
  if ui.IsItemHovered() then ui.SetTooltip("Close Dicewatch") end
  if compact and not inline_picker then round_picker(plugin, state, width) end
  ui.Separator()
end

local function round_card(round, id, selected, width, height, scale, detail, tooltip_detail)
  local x, y = ui.GetCursorScreenPos()
  local pressed
  if selected then pressed = styled_button(id, width, height, selected_colors)
  else pressed = ui.Button(id, width, height) end
  local inset = 7 * scale
  local _, line = ui.CalcTextSize("Ag")
  if not detail then
    if not round.ui_detail then
      if round.closed then
        round.ui_detail = round.status
      elseif round.remaining >= 0 then
        round.ui_detail = time_text(round.remaining)
        round.ui_time_left = round.ui_detail .. " left"
      else
        round.ui_detail = string.format("%d %s", round.total, round.total == 1 and "roll" or "rolls")
      end
    end
    detail = round.ui_time_left and ui.CalcTextSize(round.ui_time_left) <= width - 2 * inset
      and round.ui_time_left or round.ui_detail
  end
  clipped_text(x + inset, y + 5 * scale, width - 2 * inset, line, selected and accent or ink, range_text(round))
  clipped_text(x + inset, y + line + 7 * scale, width - 2 * inset, line, ink, round.label)
  clipped_text(x + inset, y + 2 * line + 8 * scale, width - 2 * inset, line, muted, detail)
  if ui.IsItemHovered() then
    local tooltip = round.label .. " · " .. range_text(round) .. " · " .. (tooltip_detail or detail)
    if round.date and round.date ~= "" then tooltip = tooltip .. " · " .. round.date end
    ui.SetTooltip(tooltip)
  end
  return pressed
end

local function card_layout(available, scale)
  local columns = available >= 416 * scale and 4 or available >= 208 * scale and 2 or 1
  local _, line = ui.CalcTextSize("Ag")
  return columns, 3 * line + 13 * scale, 6 * scale
end

local function card_width(count, columns, gap, scale)
  local available = ui.GetContentRegionAvail()
  return count == 1 and math.min(available, 228 * scale) or (available - (columns - 1) * gap) / columns
end

local function round_cards(plugin, state, scale)
  local available = ui.GetContentRegionAvail()
  local left = ui.GetCursorPos()
  ui.TextDisabled("Loot rounds")
  local button_width = 69 * scale
  if available >= 159 * scale then ui.SameLine(left + available - button_width) end
  if styled_button("+ Round", button_width, 0, flat_colors) then open_form("new", state.defaults or {}) end

  local rounds = card_rounds(state)
  if #rounds == 0 then
    ui.TextDisabled("No open rounds")
    return
  end

  local columns, height, gap = card_layout(available, scale)
  local scrolling = #rounds > columns * 2
  if not scrolling or ui.BeginChild("##round-cards", 0, 2 * height + gap, false) then
    local width = card_width(#rounds, columns, gap, scale)
    for index, round in ipairs(rounds) do
      if (index - 1) % columns ~= 0 then ui.SameLine(0, gap) end
      local selected = round.id == state.selected
      if not round.ui_card then round.ui_card = "##round" .. round.id end
      if round_card(round, round.ui_card, selected, width, height, scale) and not selected then
        act(plugin, "select", round.id)
      end
    end
  end
  if scrolling then ui.EndChild() end
end

local function round_controls(plugin, round, scale, compact)
  if round.closed then
    if compact and type(round.summary) == "string" and round.summary ~= "" and ui.Button("Results") then
      panel = "results"
    end
    return
  end

  if not round.ui_timer then
    round.ui_timer = round.remaining >= 0 and ("Auto " .. time_text(round.remaining)) or "Auto end"
  end
  ui.SetNextItemWidth(111 * scale)
  if ui.BeginCombo("##auto-end", round.ui_timer) then
    for _, seconds in ipairs(timer_presets) do
      if ui.Selectable(seconds == 0 and "Off" or (seconds .. " seconds"), seconds == 0 and round.remaining < 0) then
        timer_edit = nil
        act(plugin, "timer", round.id, seconds)
      end
    end
    if ui.Selectable("Custom…") then
      timer_edit = round.id
      timer_text = tostring(round.remaining > 0 and round.remaining or 30)
    end
    ui.EndCombo()
  end
  ui.SameLine(0, 6 * scale)
  if styled_button("End", 43 * scale, 0, primary_colors) then
    timer_edit = nil
    act(plugin, "end", round.id)
  end
end

local function custom_timer(plugin, round, scale)
  if timer_edit == round.id and not round.closed then
    timer_text = seconds_input("##timer-seconds", timer_text, 76 * scale)
    ui.SameLine()
    local seconds = duration_of(timer_text)
    if action_button("Set seconds", seconds ~= nil) then
      timer_edit = nil
      act(plugin, "timer", round.id, seconds)
    end
    ui.SameLine()
    if ui.Button("Cancel") then timer_edit = nil end
  end
end

local function save_award(plugin, receipt, player)
  local result = act(plugin, "award", receipt.key, player)
  local ok = type(result) == "table" and result.ok == true
  local message = type(result) == "table" and result.message or ""
  if type(message) ~= "string" or message == "" then
    message = ok and "Award saved." or "Could not save the award recipient."
  end
  award_feedback = { key = receipt.key, ok = ok, message = message }
  if ok then
    ledger.refresh_at = 0
    if ledger.award_key == receipt.key then ledger.award_draft = player end
  end
end

local function award_status(round)
  local recipient = round.recipient or ""
  ui.TextWrapped("Awarded to  " .. (recipient == "" and "Unawarded" or recipient))
  if award_feedback and award_feedback.key == round.key then
    wrap_tint(award_feedback.ok and muted or warning, award_feedback.message)
  end
end

local roll_geometry = {}

local function roll_row(first, player, value, status, selected, heading)
  local g = roll_geometry
  local x, y = ui.GetCursorScreenPos()
  local text_y = y + (g.height - g.line) / 2
  if selected then rectangle(x, y, g.width, g.height, emphasis) end
  local right = x + g.width - g.inset - g.status
  local value_width = ui.CalcTextSize(value)
  clipped_text(x + g.inset, text_y, g.first - g.inset, g.line, muted, first)
  clipped_text(x + g.first, text_y, g.width - g.first - g.value - g.status - 2 * g.inset,
    g.line, heading and muted or ink, player)
  draw_text(right - value_width, text_y, heading and muted or (selected and accent or ink), value)
  if g.status > 0 then
    clipped_text(right + g.inset * 2, text_y, g.status - g.inset, g.line, status == "Late" and warning or muted, status)
  end
  rectangle(x, y + g.height - 1, g.width, 1, rule)
  ui.Dummy(g.width, g.step)
end

local function roll_table(plugin, round, key, show_heading, scale, width, pagination)
  local ranked = key == "ranked"
  local ranked_entries = round.ranked or empty
  local entries = ranked and ranked_entries or (round.log or empty)
  local leader_roll = round.leader_value or (ranked_entries[1] and ranked_entries[1].value)
  local total = ranked and round.ranked_total or round.log_total
  local supplied_page = ranked and round.ranked_page or round.log_page
  local can_award = round.closed and type(round.key) == "string" and round.key ~= ""
  pagination = pagination or pages
  if show_heading then ui.Text(ranked and "Ranked" or "Roll log") end
  if #entries == 0 then
    pagination[key] = 1
    ui.TextDisabled(ranked and "No eligible rolls yet" or "No rolls yet")
    if show_heading then ui.Dummy(width, 0) end
    return
  end

  local max_page = math.ceil((total or #entries) / page_size)
  local page = supplied_page or math.min(pagination[key], max_page)
  local _, line = ui.CalcTextSize("Ag")
  local g = roll_geometry
  g.width, g.line, g.inset, g.first, g.value = width, line, 6 * scale, 47 * scale, 45 * scale
  g.status = ranked and 0 or math.min(width * 0.32, 87 * scale)
  g.height, g.step = line + 8 * scale, line + 4 * scale
  local offset = (page - 1) * page_size
  local first = supplied_page and 1 or offset + 1
  local last = supplied_page and #entries or math.min(page * page_size, #entries)
  roll_row(ranked and "Rank" or "Time", "Player", "Roll", "Status", false, true)
  for index = first, last do
    local entry = entries[index]
    local leading = ranked and entry.rank == 1 or (entry.status == "Counted" and entry.value == leader_roll)
    if not entry.ui_first then
      entry.ui_first = ranked and tostring(entry.rank) or time_text(entry.time)
      entry.ui_value = tostring(entry.value)
    end
    roll_row(entry.ui_first, entry.player, entry.ui_value, entry.status or "", leading, false)
    if can_award and entry.status ~= "Late" then
      if not entry.ui_award then
        local original = supplied_page and offset + index or index
        -- The newest roll appears first. Keep an open award menu tied to its original roll.
        if not ranked then original = (total or #entries) - original + 1 end
        entry.ui_award = "##award-" .. round.key .. "-" .. key .. "-" .. original
      end
      if ui.BeginPopupContextItem(entry.ui_award) then
        ui.TextDisabled(entry.player)
        if ui.MenuItem("Award", false, entry.player ~= round.recipient) then save_award(plugin, round, entry.player) end
        ui.EndPopup()
      end
    end
  end
  if max_page > 1 then
    if action_button(ranked and "Prev##ranked" or "Prev##log", page > 1) then page = page - 1 end
    ui.SameLine()
    ui.TextDisabled(string.format("%d/%d", page, max_page))
    ui.SameLine()
    if action_button(ranked and "Next##ranked" or "Next##log", page < max_page) then page = page + 1 end
  end
  pagination[key] = page
end

local function heading_line(width, line, shade, text)
  local x, y = ui.GetCursorScreenPos()
  clipped_text(x, y, width, line, shade, text)
  ui.Dummy(width, line)
end

local function round_heading(plugin, round, scale, compact)
  local width = ui.GetContentRegionAvail()
  local actions_width = (round.closed and 82 or 160) * scale
  local gap = 8 * scale
  local beside = width >= actions_width + (compact and 130 or 165) * scale and (not round.closed or compact)
  local info_width = beside and width - actions_width - gap or width
  local _, line = ui.CalcTextSize("Ag")
  if not round.ui_heading then round.ui_heading = "●  " .. round.status:upper() end
  ui.BeginGroup()
  heading_line(info_width, line, round.closed and muted or good, round.ui_heading)
  if compact then
    if round.leader and round.leader ~= "" then heading_line(info_width, line, accent, round.leader) end
  else
    heading_line(info_width, line, ink, round.label)
    if not round.ui_rule_text then
      local text = range_text(round)
      if round.order == "high" then text = text .. " · High wins" end
      if round.order == "low" then text = text .. " · Low wins" end
      if round.linked then text = text .. " · Linked item" end
      round.ui_rule_text = text
    end
    heading_line(info_width, line, muted, round.ui_rule_text)
  end
  ui.EndGroup()
  if beside then ui.SameLine(0, gap) end
  round_controls(plugin, round, scale, compact)
  custom_timer(plugin, round, scale)
end

local function round_views(plugin, state, round, scale)
  local view = state.view or "ranked"
  local width = ui.GetContentRegionAvail()
  if not round.ui_excluded then
    local excluded = round.total - round.counted
    round.ui_excluded = excluded > 0 and string.format("%d excluded", excluded) or ""
  end
  local excluded_text = round.ui_excluded
  local left = ui.GetCursorPos()
  for index, choice in ipairs(views) do
    if index > 1 then ui.SameLine(0, 4 * scale) end
    local button_width = ui.CalcTextSize(choice[2]) + 16 * scale
    local clicked
    if choice[1] == view then clicked = styled_button(choice[2], button_width, 0, selected_colors)
    else clicked = ui.Button(choice[2], button_width) end
    if clicked and choice[1] ~= view then act(plugin, "layout", choice[1], false) end
  end
  if excluded_text ~= "" then
    local text_width = ui.CalcTextSize(excluded_text)
    if width >= 175 * scale + text_width then ui.SameLine(left + width - text_width) end
    ui.TextDisabled(excluded_text)
  end

  if view == "ranked" then
    roll_table(plugin, round, "ranked", false, scale, width)
  elseif view == "log" then
    roll_table(plugin, round, "log", false, scale, width)
  else
    local beside = width >= 536 * scale
    local gap = 15 * scale
    local rank_width = beside and math.floor((width - gap) * 0.40) or width
    local log_width = beside and width - gap - rank_width or width
    ui.BeginGroup()
    roll_table(plugin, round, "ranked", true, scale, rank_width)
    ui.EndGroup()
    local x, y, _, bottom = ui.GetItemRect()
    if beside then ui.SameLine(0, gap) else ui.Spacing() end
    ui.BeginGroup()
    roll_table(plugin, round, "log", true, scale, log_width)
    ui.EndGroup()
    if beside then
      local _, _, _, other_bottom = ui.GetItemRect()
      rectangle(x + rank_width + gap / 2, y, 1, math.max(bottom, other_bottom) - y, rule)
    end
  end
end

local function round_footer(round, scale)
  ui.Separator()
  local available = ui.GetContentRegionAvail()
  local left = ui.GetCursorPos()
  local has_result = round.closed and type(round.summary) == "string" and round.summary ~= ""
  local button_width = 68 * scale
  if not round.ui_summary then
    round.ui_summary = round.closed and round.leader and round.leader ~= "" and round.leader
      or string.format("%d %s · %d %s", round.counted, round.counted == 1 and "player" or "players",
        round.total, round.total == 1 and "roll" or "rolls")
  end
  local summary = round.ui_summary
  if has_result and ui.CalcTextSize(summary) + button_width + 10 * scale <= available then
    ui.TextDisabled(summary)
    ui.SameLine(left + available - button_width)
  else
    wrap_tint(muted, summary)
  end
  if has_result and styled_button("Results", button_width, 0, flat_colors) then panel = "results" end
end

local function current_round(plugin, state, scale, compact)
  if not compact then
    round_cards(plugin, state, scale)
    ui.Separator()
  end
  local round = state.current
  if not round then
    ui.TextDisabled(state.ready and "No round selected" or "Roll tracking is unavailable")
    if compact and ui.Button("+ Round") then open_form("new", state.defaults or {}) end
    return
  end

  round_heading(plugin, round, scale, compact)
  if (round.dropped or 0) > 0 then
    tint(warning, string.format("%d beyond the roll limit", round.dropped))
  end
  if compact then return end

  ui.Separator()
  round_views(plugin, state, round, scale)
  round_footer(round, scale)
  if round.closed and round.key then award_status(round) end
end

local function back(title, destination)
  if ui.Button("Back") then
    pending_start = nil
    panel = destination or "round"
  end
  ui.SameLine()
  ui.Text(title)
  ui.Separator()
end

local function rules_form(plugin, state, scale)
  local is_new = panel == "new"
  if is_new then
    back("New round")
    if panel == "round" then return end
    ui.SetNextItemWidth(-1)
    draft.label = ui.InputTextWithHint("##label", "Item or round name (optional)", draft.label, 161)
    ui.TextDisabled("Roll range")
    local picked = basic_combo("##range-preset", draft.range_choice, ranges, 128 * scale)
    if picked ~= draft.range_choice then
      draft.range = picked == "custom" and ("0-" .. draft.range_choice) or picked
      draft.range_choice = picked
    end
    if picked == "custom" then
      ui.SameLine()
      ui.SetNextItemWidth(-1)
      draft.range = ui.InputTextWithHint("##range", "Max or min-max", draft.range, 16)
    end
  end
  draft.duplicate = basic_combo("Count per player##duplicates", draft.duplicate, duplicates, 131 * scale)
  draft.order = basic_combo("Winner##order", draft.order, orders, 131 * scale)
  draft.duration = seconds_input("Auto end (seconds, 0 off)##duration", draft.duration, 64 * scale)
  local seconds = duration_of(draft.duration)
  if seconds == nil then ui.TextDisabled("Enter 0 to 3600 seconds") end
  if is_new then
    if action_button("Start round", state.ready and seconds ~= nil and draft.range:find("%S") ~= nil, primary_colors) then
      pending_start = state.selected or 0
      act(plugin, "start", draft.range, draft.label, draft.duplicate, draft.order, seconds)
    end
  else
    draft.record_late = ui.Checkbox("Record late rolls for 30s", draft.record_late)
    ui.TextWrapped("Late rolls appear in the roll log and ledger. They never count toward standings.")
    if action_button("Save defaults", state.ready and seconds ~= nil, primary_colors) then
      act(plugin, "defaults", draft.duplicate, draft.order, seconds, draft.record_late)
      panel = "round"
    end
  end
end

local function read_only_text(id, text, height)
  ui.InputTextMultiline(id, text, #text + 1, -1, height,
    ui.InputTextFlags.ReadOnly | ui.InputTextFlags.AutoSelectAll)
end

local function announcement_group(label, event, prefs, scale)
  local mode_key, channel_key = event .. "_mode", event .. "_channel"
  local width = ui.GetContentRegionAvail()
  ui.Text(label)
  prefs[mode_key] = setting_buttons(event .. "-mode", prefs[mode_key], announcement_modes, scale)
  local mode = prefs[mode_key]
  if mode == "send" then
    if width >= 332 * scale then ui.SameLine(0, 9 * scale) end
    prefs[channel_key] = basic_combo("Channel##" .. event, prefs[channel_key], announcement_channels, 105 * scale)
  end
  if mode == "off" then
    ui.TextDisabled("Announcements off")
    return
  end
  ui.TextDisabled(mode == "copy" and "Clipboard preview" or ("Chat preview · " .. (chat_commands[prefs[channel_key]] or "")))
  local preview = prefs[event .. "_preview"]
  if type(preview) == "string" and preview ~= "" then ui.TextWrapped(preview) end
end

local function settings_panel(plugin, state, scale)
  back("Settings")
  if panel ~= "settings" then return end
  settings_tab = setting_buttons("settings", settings_tab, settings_tabs, scale)
  ui.Separator()
  if settings_tab == "defaults" then
    rules_form(plugin, state, scale)
    return
  end

  local saved, prefs = state.announcements, announcement_draft
  if type(saved) ~= "table" then
    ui.TextDisabled("Announcement settings are unavailable.")
    return
  end
  prefs.start_preview, prefs.award_preview = saved.start_preview, saved.award_preview
  announcement_group("When a round opens", "start", prefs, scale)
  ui.TextDisabled("For rounds opened with Auto-send")
  prefs.announce_countdown = ui.Checkbox("Announce 20s, 10s and close", prefs.announce_countdown)
  prefs.announce_winner = ui.Checkbox("Announce winner when roll closes", prefs.announce_winner)
  ui.Separator()
  announcement_group("When an award is saved", "award", prefs, scale)
  local sending = prefs.start_mode == "send" or prefs.award_mode == "send"
  local copying = prefs.start_mode == "copy" or prefs.award_mode == "copy"
  if sending and saved.chat_allowed == false then
    wrap_tint(warning, "Chat permission is unavailable here. Auto-send will keep the announcement available to copy.")
  elseif copying and saved.clipboard_available == false then
    ui.TextWrapped("Automatic clipboard access is unavailable here. You can select and copy the announcement text.")
  end

  ui.Separator()
  local changed = prefs.start_mode ~= saved.start_mode or prefs.start_channel ~= saved.start_channel or
    prefs.award_mode ~= saved.award_mode or prefs.award_channel ~= saved.award_channel or
    prefs.announce_winner ~= (saved.announce_winner ~= false) or
    prefs.announce_countdown ~= (saved.announce_countdown == true)
  if action_button("Save announcements", changed, primary_colors) then
    local result = act(plugin, "announcements", prefs.start_mode, prefs.start_channel, prefs.award_mode, prefs.award_channel,
      prefs.announce_winner, prefs.announce_countdown)
    announcement_feedback = type(result) == "table" and result or { ok = false, message = "Could not save announcements." }
  end
  if announcement_feedback and type(announcement_feedback.message) == "string" and announcement_feedback.message ~= "" then
    wrap_tint(announcement_feedback.ok and muted or warning, announcement_feedback.message)
  end
end

local function announcement_notice(plugin, notice, scale, compact)
  if type(notice) ~= "table" or type(notice.message) ~= "string" or notice.message == "" then
    notice_view = nil
    return
  end
  local blocked = notice.kind == "blocked"
  if not notice_view or notice_view.revision ~= notice.revision or notice_view.message ~= notice.message then
    notice_view = { revision = notice.revision, message = notice.message, expanded = blocked and not compact }
  end
  ui.Separator()
  local event = notice.event == "award" and "Award saved" or "Round opened"
  local status = type(notice.status) == "string" and notice.status ~= "" and notice.status or "Announcement available"
  local label = notice_view.expanded and "Hide text" or "Show text"
  local line = event .. " · " .. status
  local shade = blocked and warning or (notice.kind == "sent" and good or accent)
  local button_width = ui.CalcTextSize(label) + ui.CalcTextSize("Dismiss") + 46 * scale
  local inline = ui.CalcTextSize(line) + button_width <= ui.GetContentRegionAvail()
  if inline then tint(shade, line) else wrap_tint(shade, line) end
  if inline then ui.SameLine() end
  if ui.Button(label .. "##announcement") then
    notice_view.expanded = not notice_view.expanded
  end
  ui.SameLine()
  if ui.Button("Dismiss##announcement") then
    act(plugin, "announcement_dismiss", notice.revision)
    return
  end
  if not notice_view.expanded then return end
  read_only_text("##announcement-text-" .. tostring(notice.revision), notice.message, 61 * scale)
  if ui.Button("Copy text##announcement") then
    local result = act(plugin, "announcement_copy", notice.revision)
    if type(result) == "table" and type(result.message) == "string" then
      notice_view.copy_feedback = result
    else
      notice_view.copy_feedback = { ok = false, message = "Could not copy automatically." }
    end
  end
  if notice_view.copy_feedback and notice_view.copy_feedback.message ~= "" then
    wrap_tint(notice_view.copy_feedback.ok and muted or warning, notice_view.copy_feedback.message)
  end
  ui.TextWrapped("Click the text, then press Ctrl+A and Ctrl+C to copy.")
end

local function results_text(round, scale)
  if not round then return end
  ui.TextWrapped(round.label)
  if round.status then ui.TextDisabled(round.status) end
  if round.leader and round.leader ~= "" then wrap_tint(accent, round.leader) end
  local summary = round.summary
  if type(summary) == "string" and summary ~= "" then
    read_only_text("##summary", summary, 122 * scale)
  end
end

local function load_ledger(plugin, state)
  local now = ui.GetTime()
  local revision, session = state.ledger_revision, state.ledger_session
  local changed = revision ~= ledger.revision or session ~= ledger.session
  if now >= ledger.refresh_at or changed then
    local data
    if plugin.ledger then
      if ledger.key then data = plugin.ledger(ledger.key) else data = plugin.ledger() end
    end
    if type(data) ~= "table" then data = { error = "Loot Ledger is unavailable." } end
    if ledger.data and type(data.current_session) == "string" and data.current_session ~= "" and
      ledger.data.current_session ~= data.current_session then
      ledger.key, ledger.filter, ledger.award_key = nil, "", nil
      discord = { page = 1 }
    elseif changed then
      discord.pages = nil
    end
    ledger.revision, ledger.session = revision, session
    ledger.data, ledger.refresh_at = data, revision == nil and now + 0.5 or math.huge
  end
  return ledger.data
end

local function session_options(data, all_sessions)
  if not data.ui_sessions then
    local options, combined, index = {}, {{ "", "All sessions" }}, {}
    for _, session in ipairs(data.sessions or empty) do
      local option = { session.key, session.label }
      options[#options + 1], combined[#combined + 1], index[session.key] = option, option, true
    end
    data.ui_sessions, data.ui_all_sessions, data.ui_session_keys = options, combined, index
  end
  return all_sessions and data.ui_all_sessions or data.ui_sessions
end

local function ledger_entries(data)
  if ledger.entries_data ~= data or ledger.entries_filter ~= ledger.filter then
    local entries, indices = {}, {}
    for _, entry in ipairs(data.entries or empty) do
      if ledger.filter == "" or entry.session == ledger.filter then
        entries[#entries + 1] = entry
        indices[entry.key] = #entries
      end
    end
    ledger.entries_data, ledger.entries_filter = data, ledger.filter
    ledger.entries, ledger.indices = entries, indices
  end
  return ledger.entries, ledger.indices
end

local function record_cards(data, scale)
  local entries, indices = ledger_entries(data)
  local selected_index = indices[ledger.key] or 1
  if #entries == 0 then
    ui.TextDisabled("No completed rounds for this selection.")
    return nil
  end

  local columns, height, gap = card_layout(ui.GetContentRegionAvail(), scale)
  local width = card_width(#entries, columns, gap, scale)
  local per_page = columns * 2
  local page = (selected_index - 1) // per_page + 1
  local page_count = math.ceil(#entries / per_page)
  local first = (page - 1) * per_page + 1
  local chosen = entries[selected_index]
  local selected_key = chosen.key
  for i = first, math.min(first + per_page - 1, #entries) do
    if (i - first) % columns ~= 0 then ui.SameLine(0, gap) end
    local entry = entries[i]
    if not entry.ui_card then
      local recipient = entry.recipient or ""
      entry.ui_awarded = recipient ~= "" and ("Awarded to " .. recipient) or "Unawarded"
      entry.ui_card = "##ledger-round-" .. entry.key
      if entry.date and entry.date ~= "" then
        entry.ui_date = entry.date:match("^%d%d%d%d%-(%d%d%-%d%d %d%d:%d%d)$") or entry.date
        entry.ui_full_detail = entry.ui_date .. " · " .. entry.ui_awarded
      end
    end
    local detail = entry.ui_awarded
    if entry.ui_date then
      detail = ui.CalcTextSize(entry.ui_full_detail) <= width - 14 * scale and entry.ui_full_detail or entry.ui_date
    end
    if round_card(entry, entry.ui_card, entry.key == selected_key, width, height, scale, detail, entry.ui_awarded) then
      chosen = entry
    end
  end
  if page_count > 1 then
    local previous = action_button("Prev##ledger-rounds-page", page > 1)
    ui.SameLine()
    ui.TextDisabled(string.format("Page %d of %d", page, page_count))
    ui.SameLine()
    local next_page = action_button("Next##ledger-rounds-page", page < page_count)
    if previous then chosen = entries[first - per_page] end
    if next_page then chosen = entries[first + per_page] end
  end
  return chosen
end

local function award_editor(plugin, entry, scale)
  local recipient = entry.recipient or ""
  if ledger.award_key ~= entry.key then
    ledger.award_key, ledger.award_draft, ledger.saved_recipient = entry.key, recipient, recipient
  elseif recipient ~= ledger.saved_recipient then
    if ledger.award_draft == ledger.saved_recipient then ledger.award_draft = recipient end
    ledger.saved_recipient = recipient
  end

  award_status(entry)
  local save_width = 56 * scale
  local clear_width = recipient ~= "" and 58 * scale or 0
  local gap = 6 * scale
  local available = ui.GetContentRegionAvail()
  local clear_inline = available >= 160 * scale + save_width + clear_width + 2 * gap
  ui.SetNextItemWidth(math.max(82 * scale, available - save_width - gap - (clear_inline and clear_width + gap or 0)))
  ledger.award_draft = ui.InputTextWithHint("##award-recipient", "Player name", ledger.award_draft, 65)
  ui.SameLine(0, gap)
  local cleaned = ledger.award_draft:match("^%s*(.-)%s*$")
  local submit = action_button("Save##award", cleaned ~= recipient, primary_colors)
  if clear_width > 0 then
    if clear_inline then ui.SameLine(0, gap) end
    if ui.Button("Clear##award", clear_width) then
      cleaned, submit = "", true
    end
  end
  if submit then save_award(plugin, entry, cleaned) end
end

local ledger_views = { { "ranked", "Ranked" }, { "log", "Roll log" }, { "summary", "Result text" } }

local function ledger_panel(plugin, state, scale)
  back("Loot Ledger")
  if panel ~= "ledger" then return end
  local data = load_ledger(plugin, state)
  if type(data.error) == "string" and data.error ~= "" then wrap_tint(warning, data.error) end
  local sessions = session_options(data, true)
  if ledger.filter ~= "" and not data.ui_session_keys[ledger.filter] then ledger.filter = "" end
  local width = ui.GetContentRegionAvail()
  local export_width = 135 * scale
  local inline = width >= 265 * scale
  local filter = basic_combo("##ledger-session", ledger.filter, sessions, inline and width - export_width - 6 * scale or -1)
  if filter ~= ledger.filter then ledger.filter, ledger.key = filter, nil end
  if inline then ui.SameLine(0, 6 * scale) end
  if ui.Button("Discord summary", export_width) then
    panel = "discord"
    discord = { session = ledger.filter ~= "" and ledger.filter or data.current_session, page = 1 }
    return
  end

  local chosen = record_cards(data, scale)
  if not chosen then return end
  if chosen.key ~= ledger.key then
    ledger.key, ledger.refresh_at = chosen.key, 0
    ledger.pages.ranked, ledger.pages.log = 1, 1
    data = load_ledger(plugin, state)
  end
  local entry = data.selected
  if not entry or entry.key ~= chosen.key then
    ui.TextDisabled("Details for this round are unavailable.")
    return
  end

  ui.Separator()
  ui.TextWrapped(entry.label)
  ui.TextDisabled(entry.date and entry.date ~= "" and (entry.date .. " · " .. entry.status) or entry.status)
  wrap_tint(accent, "Roll result  " .. (entry.leader and entry.leader ~= "" and entry.leader or "No eligible rolls"))
  award_editor(plugin, entry, scale)
  ui.Separator()
  ledger.view = basic_combo("##record-view", ledger.view, ledger_views, 132 * scale)
  if ledger.view == "summary" then
    if type(entry.summary) == "string" and entry.summary ~= "" then
      read_only_text("##ledger-record-text", entry.summary, 116 * scale)
    end
  else
    roll_table(plugin, entry, ledger.view, false, scale, width, ledger.pages)
  end
end

local function discord_panel(plugin, state, scale)
  back("Discord summary", "ledger")
  if panel ~= "discord" then return end
  local data = load_ledger(plugin, state)
  local options = session_options(data, false)
  if #options == 0 then
    ui.TextDisabled("No completed sessions available.")
    return
  end
  if not data.ui_session_keys[discord.session] then
    discord.session = data.ui_session_keys[data.current_session] and data.current_session or options[1][1]
    discord.pages, discord.page = nil, 1
  end
  local selected = basic_combo("##discord-session", discord.session, options, -1)
  if selected ~= discord.session then discord.session, discord.pages, discord.page = selected, nil, 1 end
  if not discord.pages then
    local pages = plugin.raid_summary and plugin.raid_summary(discord.session)
    discord.error = type(pages) ~= "table"
    discord.pages = discord.error and {} or pages
    discord.page = math.max(1, math.min(discord.page, #discord.pages))
  end
  if discord.error then
    wrap_tint(warning, "Could not load the Discord summary.")
    return
  elseif #discord.pages == 0 then
    ui.TextDisabled("No completed rounds in this session.")
    return
  end
  if #discord.pages > 1 then
    if action_button("Previous##discord-page", discord.page > 1) then discord.page = discord.page - 1 end
    ui.SameLine()
    ui.TextDisabled(string.format("Page %d of %d", discord.page, #discord.pages))
    ui.SameLine()
    if action_button("Next##discord-page", discord.page < #discord.pages) then discord.page = discord.page + 1 end
  end
  ui.TextWrapped("Click the report, then use Select All and Copy (Ctrl+A, Ctrl+C or the Command equivalents).")
  local text = discord.pages[discord.page]
  if type(text) == "string" then
    local id = string.format("##discord-text-%s-%s-%d", discord.session, ledger.revision or "", discord.page)
    read_only_text(id, text, 174 * scale)
  end
end

local incoming_window = "Dicewatch Incoming Rolls"
local incoming_standings = {
  leading = { good, "Leading" },
  behind = { warning, "Behind" },
  tied = { accent, "Tied" },
}

local function incoming_feedback(round, message)
  incoming.feedback = { id = round.id, message = message, expires = ui.GetTime() + 8 }
end

local function incoming_action(plugin, action, round)
  local reply = plugin.action(action, round.id)
  incoming.refresh_at, flags_at = 0, 0
  if type(reply) ~= "table" or not reply.ok then
    local fallback = action == "incoming_roll" and "Could not submit the roll." or "Could not pass on this roll."
    incoming_feedback(round, type(reply) == "table" and reply.message or fallback)
  elseif incoming.feedback and incoming.feedback.id == round.id then
    incoming.feedback = nil
  end
end

local function incoming_text(text, width, shade)
  local x, y = ui.GetCursorScreenPos()
  local measured, height = ui.CalcTextSize(text)
  clipped_text(x, y, width, height, shade, text)
  ui.Dummy(width, height)
  if measured > width and ui.IsItemHovered() then ui.SetTooltip(text) end
end

local function inspect_incoming_item(round, width, scale)
  local label = round.label ~= "" and round.label or "Loot roll"
  if round.item_tag == "" then
    incoming_text(label, width, ink)
    return
  end

  local x, y = ui.GetCursorScreenPos()
  local measured, height = ui.CalcTextSize(label)
  local link_width = math.max(1, math.min(width, measured))
  local clicked = ui.InvisibleButton("##item", link_width, height + 3 * scale, ui.ButtonFlags.EnableNav)
  local shade = ui.IsItemHovered() and amber_hover or accent
  clipped_text(x, y, link_width, height, shade, label)
  ui.DrawLine(x, y + height, x + link_width, y + height, shade[1], shade[2], shade[3], 1)
  if ui.IsItemHovered() then ui.SetTooltip(measured > width and (label .. "\nOpen item details") or "Open item details") end
  if clicked then
    local api = hs.UI
    local link = api and api.chat and api.chat.Link
    if not link or not pcall(link, 1, 27, round.item_tag) then
      incoming_feedback(round, "Item details are unavailable.")
    end
  end
end

local function incoming_round(plugin, round, scale)
  ui.PushID(round.id)
  local width = ui.GetContentRegionAvail()
  local left = ui.GetCursorPos()
  local gap = 6 * scale
  if not round.ui_timer then
    local timer = not round.open and "Closed"
      or round.time_left >= 0 and time_text(round.time_left) .. " left" or "Open"
    round.ui_timer = "●  " .. timer
    round.ui_host = round.host .. " · " .. round.channel
    if round.round_number and round.round_number ~= "" then round.ui_host = round.ui_host .. " · Round " .. round.round_number end
    round.ui_result = round.value >= 0 and ("Rolled " .. round.value) or nil
    round.ui_rule_text = range_text(round) .. (round.order == "low" and " · Low wins" or " · High wins")
    local rank = round.order == "low" and "Lowest roll" or "Highest roll"
    if round.standings_source == "nearby" then
      rank = round.order == "low" and "Lowest nearby roll" or "Highest nearby roll"
    elseif not round.open and round.standings_source == "organizer" then
      rank = "Roll result"
    end
    local detail = rank .. " —"
    if round.highest >= 0 then
      detail = rank .. " " .. round.highest
      if round.highest_player ~= "" then detail = detail .. " · " .. round.highest_player end
    end
    round.ui_rank_detail = detail
  end
  local timer = round.ui_timer
  local timer_width = ui.CalcTextSize(timer)
  local inline_timer = width >= timer_width + 110 * scale
  inspect_incoming_item(round, inline_timer and width - timer_width - gap or width, scale)
  if inline_timer then ui.SameLine(left + width - timer_width) end
  tint(round.open and good or muted, timer)
  incoming_text(round.ui_host, width, muted)

  local result = round.ui_result
  local standing = round.state == "rolled" and incoming_standings[round.standing]
  local pass_text = round.state == "passed" and "Passed" or round.state == "passing" and "Passing…"
    or round.open and round.state == "rolled" and result and "Pass" or nil
  local rolling_text = round.state == "rolling" and "Rolling…"
    or round.state == "unconfirmed" and "Roll sent" or nil
  local roll_width = round.open and round.state == "ready" and 66 * scale or 0
  local result_width = 0
  if result or rolling_text then
    local result_label = result or rolling_text
    result_width = ui.CalcTextSize(result_label)
    if standing then result_width = math.max(result_width, ui.CalcTextSize(standing[2])) end
  end
  local pass_width = pass_text and (ui.CalcTextSize(pass_text) + 16 * scale) or 0
  local actions_width = math.max(roll_width, result_width) + pass_width
  if result_width > 0 and pass_width > 0 then actions_width = actions_width + gap end
  local inline_actions = actions_width > 0 and width >= actions_width + 134 * scale
  local detail_width = inline_actions and width - actions_width - gap or width
  ui.BeginGroup()
  incoming_text(round.ui_rule_text, detail_width, muted)
  incoming_text(round.ui_rank_detail, detail_width, ink)
  ui.EndGroup()
  if inline_actions then ui.SameLine(left + width - actions_width) end

  if result or rolling_text then
    ui.BeginGroup()
    tint(standing and standing[1] or muted, result or rolling_text)
    if standing then tint(standing[1], standing[2]) end
    ui.EndGroup()
  end
  if pass_text then
    if result_width > 0 then ui.SameLine(0, gap) end
    if pass_text == "Pass" then
      if action_button("Pass", round.can_pass) then incoming_action(plugin, "incoming_pass", round) end
    else
      tint(muted, pass_text)
    end
  end
  if roll_width > 0 then
    if not round.can_roll then ui.BeginDisabled() end
    local pressed = styled_button("Roll", roll_width, 0, primary_colors)
    if not round.can_roll then ui.EndDisabled() end
    if pressed and round.can_roll then incoming_action(plugin, "incoming_roll", round) end
  end

  local feedback = incoming.feedback
  if feedback and feedback.id == round.id and ui.GetTime() < feedback.expires then
    wrap_tint(warning, feedback.message)
  elseif round.status ~= "" then
    wrap_tint(muted, round.status)
  end
  ui.PopID()
end

ui.window(incoming_window, function()
  local now = ui.GetTime()
  local plugin, mask = view_bridge(now)
  if not plugin or not plugin.action or (mask and mask & 2 == 0) then
    incoming.snapshot, incoming.revision, incoming.feedback = nil, nil, nil
    incoming.refresh_at, incoming.mini, incoming.dismissed = 0, false, false
    return
  end
  if now >= incoming.refresh_at then
    incoming.refresh_at = now + 0.2
    local known = incoming.snapshot and incoming.snapshot.content_revision or 0
    local result = plugin.action("incoming", known)
    if result ~= false then incoming.snapshot = result end
  end
  local data = incoming.snapshot
  if type(data) ~= "table" or type(data.rounds) ~= "table" or #data.rounds == 0 then
    incoming.mini, incoming.feedback, incoming.dismissed = false, nil, false
    return
  end
  -- Only a new opening changes revision. Timer and standing updates should stay dismissed.
  if incoming.revision ~= data.revision then
    incoming.revision, incoming.mini, incoming.dismissed = data.revision, false, false
  end
  if incoming.dismissed then return end

  if not data.ui_count then
    local open = 0
    for _, round in ipairs(data.rounds) do
      if round.open then open = open + 1 end
    end
    data.ui_count = open == 0 and "No open rolls" or (open .. " open")
    data.ui_mini = "Incoming (" .. open .. ")"
  end
  local io = ui.GetIO()
  local scale = math.max(0.65, io.uiScale or 1)
  local width = math.floor(math.max(1, math.min((incoming.mini and 256 or 396) * scale, (io.width or 1280) - 24)))
  local height_limit = math.min(480 * scale, math.max(1, (io.height or 720) - 32))
  local rightmost = math.max(0, (io.width or 1280) - width - 12)
  local x, y, _, previous_height = ui.FindWindowRect(incoming_window)
  local lowest = math.max(0, (io.height or 720) - math.min(previous_height or height_limit, height_limit) - 12)
  if not x then
    -- Leave room at the left for the stock Item Display.
    ui.SetNextWindowPos(math.min(420 * scale, rightmost), math.min(72 * scale, lowest), ui.Cond.FirstUseEver)
  elseif x < 0 or x > rightmost or y < 0 or y > lowest then
    ui.SetNextWindowPos(math.max(0, math.min(x, rightmost)), math.max(0, math.min(y, lowest)), ui.Cond.Always)
  end
  local colors = window_style(scale)
  ui.SetNextWindowSize(width, 0, ui.Cond.Always)
  local size_constraints = ui.SetNextWindowSizeConstraints
  if size_constraints then size_constraints(width, 0, width, height_limit) end
  local flags = ui.WindowFlags.NoTitleBar | ui.WindowFlags.AlwaysAutoResize | ui.WindowFlags.NoFocusOnAppearing
  if ui.Begin(incoming_window, nil, flags) then
    local available = ui.GetContentRegionAvail()
    local title_x, title_y = ui.GetCursorScreenPos()
    local name_width, line = ui.CalcTextSize("Dicewatch")
    local height = math.max(29 * scale, line + 8 * scale)
    local button = incoming.mini and data.ui_mini or "Mini"
    local button_width = ui.CalcTextSize(button) + 14 * scale
    local gap, close_width = 6 * scale, 25 * scale
    local controls = button_width + gap + close_width
    local inline = available >= name_width + 26 * scale + gap + controls
    draw_title(title_x, title_y, available, height, line, scale)
    ui.Dummy(inline and available - controls - gap or available, height)
    if inline then ui.SameLine(0, gap) end
    if ui.Button(button, math.min(button_width, available), height) then incoming.mini = not incoming.mini end
    if ui.IsItemHovered() then
      ui.SetTooltip(incoming.mini and "Expand incoming rolls" or "Minimize incoming rolls")
    end
    if available >= controls then ui.SameLine(0, gap) end
    if styled_button("×##close", close_width, height, flat_colors) then incoming.dismissed = true end
    if ui.IsItemHovered() then ui.SetTooltip("Close until the next loot roll") end
    if not incoming.mini then
      local heading = "Incoming rolls"
      local count = data.ui_count
      local left = ui.GetCursorPos()
      local count_width = ui.CalcTextSize(count)
      tint(muted, heading)
      if available >= ui.CalcTextSize(heading) + count_width + 12 * scale then
        ui.SameLine(left + available - count_width)
      end
      tint(muted, count)
      local list_height = math.max(line, height_limit - height - 3 * line)
      local scroll_list = not size_constraints and #data.rounds * 105 * scale > list_height
      if not scroll_list or ui.BeginChild("##incoming-scroll", 0, list_height, false) then
        for _, round in ipairs(data.rounds) do
          ui.Separator()
          incoming_round(plugin, round, scale)
        end
      end
      if scroll_list then ui.EndChild() end
    end
  end
  ui.End()
  ui.PopStyleVar(8)
  ui.PopStyleColor(colors)
end)

local function read_state(plugin, now)
  local changed_view = lean and (panel ~= snapshot_panel or pages.ranked ~= snapshot_ranked or pages.log ~= snapshot_log)
  if not snapshot or now >= refresh_at or refresh_snapshot or changed_view then
    local result
    if lean and plugin.view_state then
      local known = not changed_view and not refresh_snapshot and snapshot and snapshot.revision or 0
      result = plugin.view_state(known, panel, pages.ranked, pages.log)
    end
    if result == nil and plugin.state then result = plugin.state() end
    if result ~= false then snapshot = result end
    snapshot_panel, snapshot_ranked, snapshot_log = panel, pages.ranked, pages.log
    refresh_at, refresh_snapshot = now + 0.1, false
  end
  return snapshot
end

local function reset_panel()
  panel, timer_edit, pending_start = "round", nil, nil
end

ui.window("Dicewatch", function()
  local now = ui.GetTime()
  local plugin, mask = view_bridge(now)
  if not plugin or (mask and mask & 1 == 0) then
    snapshot, refresh_at = nil, 0
    reset_panel()
    return
  end
  local state = read_state(plugin, now)
  if type(state) ~= "table" or not state.open then
    reset_panel()
    return
  end
  local selected = state.selected or 0
  if active_id ~= selected then
    active_id, timer_edit = selected, nil
    pages.ranked, pages.log = 1, 1
  end
  if pending_start ~= nil and selected ~= pending_start then
    panel, pending_start = "round", nil
  end
  if lean then state = read_state(plugin, now) or state end

  local io = ui.GetIO()
  local scale = math.max(0.65, io.uiScale or 1)
  local compact = state.mini and panel == "round"
  local width = (compact and 370 or state.view == "both" and panel == "round" and 650 or 506) * scale
  local screen_width = io.width or 1280
  width = math.floor(math.max(1, math.min(width, screen_width - 24)))
  local rightmost = math.max(0, screen_width - width - 12)
  local x, y = ui.FindWindowRect("Dicewatch")
  if x and (x < 0 or x > rightmost) then
    ui.SetNextWindowPos(math.max(0, math.min(x, rightmost)), y, ui.Cond.Always)
  elseif not x and rightmost < 60 then
    ui.SetNextWindowPos(rightmost, 60, ui.Cond.FirstUseEver)
  end
  local color_count = window_style(scale)
  ui.SetNextWindowSize(width, 0, ui.Cond.Always)
  local shown = ui.Begin("Dicewatch", true, ui.WindowFlags.NoTitleBar | ui.WindowFlags.AlwaysAutoResize)
  if shown then
    title_bar(plugin, state, scale, compact)
    if lean and panel ~= snapshot_panel then state = read_state(plugin, now) or state end
    if panel == "new" then
      rules_form(plugin, state, scale)
    elseif panel == "settings" then
      settings_panel(plugin, state, scale)
    elseif panel == "ledger" then
      ledger_panel(plugin, state, scale)
    elseif panel == "discord" then
      discord_panel(plugin, state, scale)
    elseif panel == "results" then
      back("Round results")
      if panel == "results" then
        local round = state.current
        if round and type(round.key) == "string" and round.key ~= "" then
          if ui.Button("Record award") then open_ledger(round.key) end
        end
        if panel == "results" then results_text(round, scale) end
      end
    else
      current_round(plugin, state, scale, compact)
    end
    if panel == "round" or panel == "ledger" or panel == "results" then
      announcement_notice(plugin, state.announcement, scale, compact)
    end
    if type(state.message) == "string" and state.message ~= "" and
      (state.error or state.message:find("for this session", 1, true)) then
      if state.error then wrap_tint(warning, state.message) else ui.TextWrapped(state.message) end
    end
  end
  ui.End()
  ui.PopStyleVar(8)
  ui.PopStyleColor(color_count)
end)
