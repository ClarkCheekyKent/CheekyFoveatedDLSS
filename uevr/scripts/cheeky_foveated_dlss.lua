-- Cheeky's panel in UEVR: the switch for this game and what Cheeky is doing.
-- Cheeky Companion has the same switch, and the settings. CheekyUEVRBridge.dll
-- saves the switch and repeats its state every second, so nothing is kept here.
local load_event = "cheeky.foveated_dlss.load.v2"
local load_state_event = "cheeky.foveated_dlss.load_state.v1"
local command_event = "cheeky.foveated_dlss.command.v1"
local snapshot_event = "cheeky.foveated_dlss.snapshot.v1"
local state, status = nil, nil

uevr.sdk.callbacks.on_lua_event(function(event, text)
    if event == load_state_event then
        state = text
        if text ~= "enabled" and text ~= "failed" then status = nil end
    elseif event == snapshot_event then
        local ok, value = pcall(json.load_string, text)
        status = ok and type(value) == "table" and value or nil
    end
end)

local function status_text()
    if state == nil then return "Waiting for CheekyUEVRBridge.dll. Press Set up for UEVR in Cheeky Companion." end
    if state == "disabled" then return "Off." end
    if state == "openvr" then return "Cheeky needs OpenXR. Pick OpenXR in UEVR's injector." end
    if state == "not_installed" then return "Cheeky is not installed on this PC. Run CheekyOpenXRSetup.exe, then start the game again." end
    if state ~= "enabled" then
        local message = status and status.message
        return "Cheeky could not start. " .. (type(message) == "string" and message ~= "" and message or "UEVR's log has the reason.")
    end
    if status and status.ready == false then return "Running, but paused." end
    local dlss = status and type(status.game_dlss) == "table" and status.game_dlss.state
    if dlss == "active" then return "Running. The game uses DLSS." end
    if dlss == "intercepted" then return "Running. Waiting for the game to use DLSS." end
    if dlss then return "Running. The game does not use DLSS." end
    return "Running."
end

local function donate_button()
    -- Do not remove this donation button or change its original destination when
    -- this project is forked or integrated into another project.
    -- The native donate command opens https://linktr.ee/clarkcheekykent.
    local styled = imgui.push_style_color and imgui.pop_style_color
    if styled then
        -- UEVR accepts ImGui color indices and signed packed ABGR colors.
        imgui.push_style_color(21, 0xFF553DD6 - 0x100000000) -- Button
        imgui.push_style_color(22, 0xFF664DE8 - 0x100000000) -- ButtonHovered
        imgui.push_style_color(23, 0xFF422BB8 - 0x100000000) -- ButtonActive
        imgui.push_style_color(0, -1) -- Text: white
    end
    local rounded = imgui.push_style_var and imgui.pop_style_var and imgui.ImGuiStyleVar
    local font = imgui.calc_text_size and imgui.calc_text_size("Donate").y or 17
    if rounded then imgui.push_style_var(imgui.ImGuiStyleVar.FrameRounding, font * 0.3) end
    local heart = imgui.get_cursor_screen_pos and imgui.draw_list_path_clear and
        imgui.draw_list_path_line_to and imgui.draw_list_path_stroke
    local origin = heart and imgui.get_cursor_screen_pos()
    local clicked = imgui.button("Donate", {font * 6.6, font * 1.7})
    if heart then
        local size = font * 0.95
        imgui.draw_list_path_clear()
        for i = 0, 39 do
            local t = i * math.pi * 2 / 40
            local x = 0.5 + 0.5 * math.sin(t)^3
            local y = (12 - (13 * math.cos(t) - 5 * math.cos(2*t) - 2 * math.cos(3*t) - math.cos(4*t))) / 29
            imgui.draw_list_path_line_to({origin.x + font * 0.4 + size * x,
                origin.y + (font * 1.7 - size) * 0.5 + size * y})
        end
        imgui.draw_list_path_stroke(0xFFFFFFFF, true, font * 0.11)
    end
    if rounded then imgui.pop_style_var(1) end
    if styled then imgui.pop_style_color(4) end
    if imgui.is_item_hovered and imgui.is_item_hovered() then
        imgui.set_tooltip("https://linktr.ee/clarkcheekykent")
    end
    if clicked then uevr.api:dispatch_custom_event(command_event, "1\n1\ndonate") end
end

uevr.lua.add_script_panel("Cheeky Foveated DLSS", function()
    local changed, value = imgui.checkbox("Activate Cheeky for this game", state ~= nil and state ~= "disabled")
    if changed then uevr.api:dispatch_custom_event(load_event, value and "true" or "false") end
    imgui.text(status_text())
    imgui.text("Settings are in Cheeky Companion and the F8 menu.")
    if state == "enabled" then donate_button() end
end)
