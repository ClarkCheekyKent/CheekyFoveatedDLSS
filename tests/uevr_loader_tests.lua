-- Run with Lua 5.4+: lua tests/uevr_loader_tests.lua [path/to/cheeky_foveated_dlss.lua]
local script = arg[1] or "uevr/scripts/cheeky_foveated_dlss.lua"
local function fixture(config, read_failure, menu)
    local f = {config = config or "", menu = menu or "", events = {}, messages = {}}
    local env = setmetatable({}, {__index = _G})
    env.fs = {
        read = function(name)
            if read_failure then error("unreadable profile") end
            return name == "cheeky_menu.txt" and f.menu or f.config
        end,
        write = function(name, data)
            if f.write_failure then return end
            if name == "cheeky_menu.txt" then f.menu = data else f.config = data end
        end,
    }
    env.uevr = {
        api = {dispatch_custom_event = function(_, event, data)
            f.events[#f.events + 1] = {event, data}
        end},
        sdk = {callbacks = {
            on_lua_event = function(fn) f.receive = fn end,
            on_frame = function(fn) f.frame = fn end,
        }},
        lua = {add_script_panel = function(_, fn) f.panel = fn end},
    }
    env.imgui = {
        checkbox = function(label, current)
            if label == "F8 menu on the desktop and in the headset (new)" then
                if f.menu_toggle ~= nil then local value = f.menu_toggle; f.menu_toggle = nil; return true, value end
                f.menu_checked = current
                if f.stop_after_menu then error("enough") end
                return false, current
            end
            assert(label == "Enable Cheeky for this game")
            if f.toggle ~= nil then local value = f.toggle; f.toggle = nil; return true, value end
            f.checked = current
            return false, current
        end,
        text = function(text) f.messages[#f.messages + 1] = text end,
        tree_node = function() return f.open_panel == true end,
        button = function() return false end, same_line = function() end, calc_text_size = function() return {x = 10, y = 10} end,
    }
    env.json = {load_string = function() return f.snapshot end}
    assert(loadfile(script, "t", env))()
    return f
end
local request_event = "cheeky.foveated_dlss.load.v1"
local state_event = "cheeky.foveated_dlss.load_state.v1"
local snapshot_event = "cheeky.foveated_dlss.snapshot.v1"
for _, config in ipairs({"", "disableMod=1\n", "disableMod=banana\n", "disableMod=2\n"}) do
    local f = fixture(config)
    assert(#f.events == 0, "Must register callbacks before first request")
    f.frame()
    assert(f.events[1][1] == request_event and f.events[1][2] == "false", "Default/malformed settings stay disabled")
end
local unreadable = fixture(nil, true); unreadable.frame()
assert(unreadable.events[1][2] == "false", "Read failure must remain disabled")
local f = fixture("disableMod=0\r\n")
f.frame()
assert(f.events[1][2] == "true", "Saved per-game enable must be restored")
for _ = 1, 120 do f.frame() end
assert(#f.events == 2 and f.events[2][2] == "true", "Lost startup request must be retried")
f.receive(state_event, "enabled")
f.snapshot = {protocol = 1, settings = {Width = .55}, request = 0}
f.receive(snapshot_event, "snapshot")
f.toggle = false; f.panel()
assert(f.config == "disableMod=1\n" and f.events[#f.events][2] == "false", "Disable persists and dispatches")
f.receive(snapshot_event, "late snapshot")
local before = #f.events
for _ = 1, 120 do f.frame() end
for i = before + 1, #f.events do
    assert(f.events[i][1] == request_event and f.events[i][2] == "false", "Disabled UI must not send stale edits or get commands")
end
f.toggle = true; f.panel()
assert(f.config == "disableMod=0\n" and f.events[#f.events][2] == "true", "Re-enable persists and dispatches")
f.receive(state_event, "failed"); f.panel()
assert(f.messages[#f.messages]:find("could not start"), "Startup failure must be visible without a runtime snapshot")
local bad_write = fixture()
bad_write.write_failure = true; bad_write.toggle = true; bad_write.panel(); bad_write.frame()
assert(bad_write.events[#bad_write.events][2] == "false", "Silent write failure must not change the saved enable state")
assert(table.concat(bad_write.messages, "\n"):find("Could not save"), "Persistence failure must be visible")
local cannot_save_disable = fixture("disableMod=0\n")
cannot_save_disable.write_failure = true; cannot_save_disable.toggle = false; cannot_save_disable.panel()
assert(cannot_save_disable.events[#cannot_save_disable.events][2] == "false", "Read-only profile must not prevent disabling this session")
assert(cannot_save_disable.config == "disableMod=0\n", "Failed save must be reported as session-only")
-- Cheeky's own menu: off until chosen, requested again for a plugin that starts later.
local menu_event = "cheeky.foveated_dlss.menu.v1"
local function menu_events(g)
    local found = {}
    for _, event in ipairs(g.events) do if event[1] == menu_event then found[#found + 1] = event[2] end end
    return found
end
local function started(menu)
    local g = fixture("disableMod=0\n", false, menu)
    g.frame(); g.receive(state_event, "enabled")
    g.snapshot = {protocol = 1, settings = {Width = .55}, request = 0}
    g.receive(snapshot_event, "snapshot")
    for _ = 1, 240 do g.frame() end
    return g
end
assert(#menu_events(started("")) == 0 and #menu_events(started("menu=2\n")) == 0, "The menu is not asked for by default")
local saved_menu = menu_events(started("menu=1\r\n"))
assert(#saved_menu == 2 and saved_menu[1] == "true", "A saved choice is sent to the plugin until it listens")
local g = started("")
g.open_panel = true; g.stop_after_menu = true
pcall(g.panel); assert(g.menu_checked == false, "The panel offers it")
g.menu_toggle = true; pcall(g.panel)
assert(g.menu == "menu=1\n" and menu_events(g)[1] == "true", "Turning it on persists and dispatches")
g.menu_toggle = false; pcall(g.panel)
assert(g.menu == "menu=0\n" and menu_events(g)[2] == "false", "So does turning it off")
print("PASS: UEVR Lua loader defaults, persistence, delayed handshake, disable, error handling and menu choice")
