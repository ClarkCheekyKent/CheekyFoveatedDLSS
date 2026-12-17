-- Run with Lua 5.4+: lua tests/uevr_loader_tests.lua [path/to/cheeky_foveated_dlss.lua]
-- Or: python tests/uevr_loader_tests.py, with the Lua that comes with lupa.
local script = arg and arg[1] or "uevr/scripts/cheeky_foveated_dlss.lua"
local events, messages, receive, panel, snapshot = {}, {}, nil, nil, nil
local toggle, checked, buttons, press = nil, nil, 0, false
local env = setmetatable({}, {__index = _G})
env.fs = setmetatable({}, {__index = function() error("The script keeps no files") end})
env.uevr = {
    api = {dispatch_custom_event = function(_, event, data) events[#events + 1] = {event, data} end},
    sdk = {callbacks = {on_lua_event = function(fn) receive = fn end}},
    lua = {add_script_panel = function(_, fn) panel = fn end},
}
env.imgui = {
    checkbox = function(label, current)
        assert(label == "Activate Cheeky for this game")
        checked = current
        if toggle ~= nil then local value = toggle; toggle = nil; return true, value end
        return false, current
    end,
    text = function(text) messages[#messages + 1] = text end,
    button = function() buttons = buttons + 1; return press end,
}
env.json = {load_string = function(text) if text == "bad" then error("bad JSON") end return snapshot end}
assert(loadfile(script, "t", env))()

local load_event, state_event, snapshot_event = "cheeky.foveated_dlss.load.v2", "cheeky.foveated_dlss.load_state.v1", "cheeky.foveated_dlss.snapshot.v1"
local function shown() messages = {}; buttons = 0; panel(); return messages[1] end
assert(shown():find("Waiting") and checked == false and #messages == 2, "Without the bridge it says what to do")
for state, words in pairs({disabled = "Off", openvr = "needs OpenXR", not_installed = "not installed", failed = "could not start", enabled = "Running"}) do
    receive(state_event, state)
    assert(shown():find(words) and checked == (state ~= "disabled"), state)
    assert(messages[2] == "Settings are in Cheeky Companion and the F8 menu." and buttons == (state == "enabled" and 1 or 0), state)
end
assert(#events == 0, "Showing the panel never changes the switch")

receive(state_event, "enabled")
for state, words in pairs({active = "uses DLSS", intercepted = "Waiting for the game", not_used = "does not use DLSS"}) do
    snapshot = {ready = true, game_dlss = {state = state}}; receive(snapshot_event, "snapshot")
    assert(shown():find(words), state)
end
snapshot = {ready = false}; receive(snapshot_event, "snapshot"); assert(shown():find("paused"), "Paused")
receive(snapshot_event, "bad"); assert(shown() == "Running.", "A damaged snapshot is ignored")
snapshot = {message = "Another Cheeky integration is loaded."}; receive(state_event, "failed"); receive(snapshot_event, "snapshot")
assert(shown():find("Another Cheeky"), "The reason is shown")

toggle = false; panel(); toggle = true; panel()
assert(#events == 2 and events[1][1] == load_event and events[1][2] == "false" and events[2][2] == "true", "The checkbox asks the bridge")
receive(state_event, "disabled"); shown(); assert(checked == false, "The bridge has the last word")
receive(state_event, "enabled"); press = true; panel()
assert(events[3][1] == "cheeky.foveated_dlss.command.v1" and events[3][2] == "1\n1\ndonate", "Donate")
print("PASS: UEVR panel shows the bridge's state and only the checkbox changes it")
