-- UNIWA Q100 x Omarchy (Hyprland 0.57.2 Lua config)
-- Tokyo Night palette, 720x672 square BOE NV3051F panel, 35-key physical QWERTY

hl.monitor({
    output   = "DSI-1",
    mode     = "720x672@60",
    position = "0x0",
    scale    = 1.25,
})

hl.env("XCURSOR_SIZE", "20")
hl.env("MOZ_ENABLE_WAYLAND", "1")
hl.env("QT_QPA_PLATFORM", "wayland")
hl.env("SDL_VIDEODRIVER", "wayland")
hl.env("XMODIFIERS", "@im=fcitx")
hl.env("QT_IM_MODULE", "fcitx")
hl.env("SDL_IM_MODULE", "fcitx")
hl.env("GLFW_IM_MODULE", "ibus")

hl.on("hyprland.start", function ()
    hl.exec_cmd("waybar")
    hl.exec_cmd("mako")
    hl.exec_cmd("fcitx5 -d --replace")
    hl.exec_cmd("foot -e bash -lc 'fastfetch; exec bash'")
end)

hl.config({
    ecosystem = {
        no_update_news   = true,
        no_donation_nag  = true,
    },

    general = {
        gaps_in     = 3,
        gaps_out    = 4,
        border_size = 2,
        col = {
            active_border   = { colors = { "rgba(7aa2f7ee)", "rgba(bb9af7ee)" }, angle = 45 },
            inactive_border = "rgba(24283baa)",
        },
        layout = "dwindle",
    },

    decoration = {
        rounding = 6,
        blur   = { enabled = false },
        shadow = { enabled = false },
    },

    animations = {
        enabled = true,
    },

    dwindle = {
        preserve_split = true,
    },

    misc = {
        force_default_wallpaper  = 0,
        disable_hyprland_logo    = true,
        disable_splash_rendering = true,
        background_color         = 0xff1a1b26,
        -- Prevent pocket keypresses / touchpad brushes from waking screen; Power button handles wake
        key_press_enables_dpms   = false,
        mouse_move_enables_dpms  = false,
    },

    input = {
        kb_layout    = "us",
        follow_mouse = 1,
        repeat_rate  = 30,
        repeat_delay = 300,
        touchpad = {
            natural_scroll         = true,
            tap_to_click           = true,
            disable_while_typing   = true,
        },
    },
})

hl.curve("fast", { type = "bezier", points = { {0.25, 0.8}, {0.25, 1.0} } })
hl.animation({ leaf = "global",     enabled = true, speed = 4, bezier = "fast" })
hl.animation({ leaf = "windows",    enabled = true, speed = 3, bezier = "fast" })
hl.animation({ leaf = "workspaces", enabled = true, speed = 3, bezier = "fast" })

-- SUPER = Side Custom Key (GPIO 69)
local mainMod = "SUPER"

-- Core Omarchy physical-QWERTY bindings
hl.bind(mainMod .. " + Return", hl.dsp.exec_cmd("foot"))
hl.bind(mainMod .. " + Space",  hl.dsp.exec_cmd("fuzzel"))
hl.bind(mainMod .. " + W",      hl.dsp.window.close())
hl.bind(mainMod .. " + F",      hl.dsp.window.fullscreen({ mode = 0 }))
hl.bind(mainMod .. " + V",      hl.dsp.window.float({ action = "toggle" }))
hl.bind(mainMod .. " + N",      hl.dsp.exec_cmd("foot -e nvim"))
hl.bind(mainMod .. " + T",      hl.dsp.exec_cmd("foot -e btop"))
hl.bind(mainMod .. " + SHIFT + B", hl.dsp.exec_cmd("firefox"))
hl.bind(mainMod .. " + Q",      hl.dsp.exec_cmd("qutebrowser"))

-- Vim-style focus navigation
hl.bind(mainMod .. " + H", hl.dsp.focus({ direction = "left" }))
hl.bind(mainMod .. " + L", hl.dsp.focus({ direction = "right" }))
hl.bind(mainMod .. " + K", hl.dsp.focus({ direction = "up" }))
hl.bind(mainMod .. " + J", hl.dsp.focus({ direction = "down" }))

-- Move windows
hl.bind(mainMod .. " + SHIFT + H", hl.dsp.window.move({ direction = "left" }))
hl.bind(mainMod .. " + SHIFT + L", hl.dsp.window.move({ direction = "right" }))
hl.bind(mainMod .. " + SHIFT + K", hl.dsp.window.move({ direction = "up" }))
hl.bind(mainMod .. " + SHIFT + J", hl.dsp.window.move({ direction = "down" }))

-- Workspace cycling (easy on 35-key QWERTY)
hl.bind(mainMod .. " + Tab",         hl.dsp.focus({ workspace = "e+1" }))
hl.bind(mainMod .. " + SHIFT + Tab", hl.dsp.focus({ workspace = "e-1" }))
for i = 1, 5 do
    hl.bind(mainMod .. " + " .. i,         hl.dsp.focus({ workspace = i }))
    hl.bind(mainMod .. " + SHIFT + " .. i, hl.dsp.window.move({ workspace = i }))
end

-- Power button short-press: Low-power standby sleep / wake toggle
hl.bind("XF86PowerOff", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl sleep-toggle"), { locked = true })

-- Side Volume+ / Volume- buttons: PipeWire audio volume
hl.bind("XF86AudioRaiseVolume", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl vol-up"),   { locked = true, repeating = true })
hl.bind("XF86AudioLowerVolume", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl vol-down"), { locked = true, repeating = true })
hl.bind(mainMod .. " + M",      hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl vol-mute"), { locked = true })

-- Screen brightness: SUPER + P/O or SUPER + Vol+/Vol-
hl.bind(mainMod .. " + P",                    hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl bl-up"),   { locked = true, repeating = true })
hl.bind(mainMod .. " + O",                    hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl bl-down"), { locked = true, repeating = true })
hl.bind(mainMod .. " + XF86AudioRaiseVolume", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl bl-up"),   { locked = true, repeating = true })
hl.bind(mainMod .. " + XF86AudioLowerVolume", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl bl-down"), { locked = true, repeating = true })

-- Physical keyboard backlight toggle: SUPER + B
hl.bind(mainMod .. " + B", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl kbd-toggle"), { locked = true })

-- Keypad capacitive touchpad manual ON/OFF toggle: SUPER + D
hl.bind(mainMod .. " + D", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl touchpad-toggle"), { locked = true })

-- Rear SGM3140 Flashlight / Torch LED toggle: SUPER + G
hl.bind(mainMod .. " + G", hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl torch-toggle"), { locked = true })

-- Front Home button (keyd: tap -> F13/XF86Tools, hold >=350ms -> F14/XF86Launch5):
--   Tap: next workspace (1..5), Shift+Tap: prev workspace, Side SUPER+Tap: move window to next
--   Hold: jump straight back to workspace 1, Side SUPER+Hold: move window to workspace 1
hl.bind("XF86Tools",                 hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl ws-next"))
hl.bind("SHIFT + XF86Tools",         hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl ws-prev"))
hl.bind(mainMod .. " + XF86Tools",   hl.dsp.exec_cmd("/usr/local/bin/q100-hwctl ws-move-next"))
hl.bind("XF86Launch5",               hl.dsp.focus({ workspace = 1 }))
hl.bind(mainMod .. " + XF86Launch5", hl.dsp.window.move({ workspace = 1 }))

-- Q100 Native Mainline Camera (Rear IMX298 + VCM AF / Front GC08A8): SUPER + SHIFT + C
hl.bind(mainMod .. " + SHIFT + C", hl.dsp.exec_cmd("/usr/local/bin/q100-camera"))
