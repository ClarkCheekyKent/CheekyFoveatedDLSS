-- Cheeky's panel in UEVR: the switch for this game and what Cheeky is doing.
-- Cheeky Companion has the same switch, and the settings. CheekyUEVRBridge.dll
-- saves the switch and repeats its state every second, so nothing is kept here.
local load_event = "cheeky.foveated_dlss.load.v2"
local load_state_event = "cheeky.foveated_dlss.load_state.v1"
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
    if state == "not_installed" then return "Cheeky is not installed on this PC. Run CheekyCompanionSetup.exe, then start the game again." end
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

uevr.lua.add_script_panel("Cheeky Foveated DLSS", function()
    local changed, value = imgui.checkbox("Activate Cheeky for this game", state ~= nil and state ~= "disabled")
    if changed then uevr.api:dispatch_custom_event(load_event, value and "true" or "false") end
    imgui.text(status_text())
    imgui.text("Settings are in Cheeky Companion and the F8 menu.")
end)
