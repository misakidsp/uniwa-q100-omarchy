# UNIWA Q100 x Omarchy — qutebrowser config
# Tuned for 4.2" 720x672 square display (576x538 @ 1.25x), 35-key physical QWERTY,
# Tokyo Night palette, and Meltype (Fcitx5 / Wayland).

config.load_autoconfig(False)

# --- General & Small-Screen Ergonomics ---
c.auto_save.session = True
c.zoom.default = "90%"
c.scrolling.smooth = True
c.scrolling.bar = "overlay"
c.confirm_quit = ["downloads"]

# Home-row link hints (no number row needed on 35-key QWERTY!)
c.hints.chars = "asdfghjkl"
c.hints.uppercase = False
c.hints.radius = 4
c.hints.padding = {"top": 1, "bottom": 1, "left": 3, "right": 3}

# Compact tab bar: auto-hide when only 1 tab is open to maximize 720x672 screen
c.tabs.show = "multiple"
c.tabs.position = "top"
c.tabs.padding = {"top": 2, "bottom": 2, "left": 5, "right": 5}
c.tabs.indicator.width = 2
c.tabs.title.format = "{index}: {current_title}"
c.tabs.title.format_pinned = "{index}"
c.tabs.max_width = 160

# Compact 1-line statusbar tailored for 576px logical width
c.statusbar.show = "always"
c.statusbar.padding = {"top": 1, "bottom": 1, "left": 4, "right": 4}
c.statusbar.widgets = ["keypress", "url", "scroll", "tabs"]

# Compact completion drawer
c.completion.height = "38%"
c.completion.scrollbar.width = 6

# Language & dark preference
c.content.headers.accept_language = "ja,en-US;q=0.9,en;q=0.8"
c.colors.webpage.preferred_color_scheme = "dark"
c.colors.webpage.bg = "#1a1b26"
c.content.blocking.method = "both"

# Search engines
c.url.default_page = "https://www.google.com"
c.url.start_pages = ["https://www.google.com"]
c.url.searchengines = {
    "DEFAULT": "https://www.google.com/search?q={}",
    "g": "https://www.google.com/search?q={}",
    "ddg": "https://duckduckgo.com/?q={}",
    "gh": "https://github.com/search?q={}",
    "aw": "https://wiki.archlinux.org/index.php?search={}",
}

# Fonts (with Japanese CJK + Emoji fallback)
c.fonts.default_family = [
    "JetBrainsMono Nerd Font",
    "Noto Sans Mono CJK JP",
    "Noto Sans CJK JP",
    "Noto Color Emoji",
]
c.fonts.default_size = "9pt"
c.fonts.hints = "bold 9pt default_family"
c.fonts.statusbar = "9pt default_family"
c.fonts.tabs.selected = "bold 9pt default_family"
c.fonts.tabs.unselected = "9pt default_family"

# --- Tokyo Night Palette ---
bg = "#1a1b26"
bg_alt = "#24283b"
bg_sel = "#364a82"
fg = "#c0caf5"
fg_dim = "#565f89"
blue = "#7aa2f7"
cyan = "#7dcfff"
purple = "#bb9af7"
green = "#9ece6a"
yellow = "#e0af68"
red = "#f7768e"

c.colors.completion.fg = fg
c.colors.completion.odd.bg = bg
c.colors.completion.even.bg = bg_alt
c.colors.completion.category.fg = blue
c.colors.completion.category.bg = bg
c.colors.completion.category.border.top = bg_alt
c.colors.completion.category.border.bottom = bg_alt
c.colors.completion.item.selected.fg = fg
c.colors.completion.item.selected.bg = bg_sel
c.colors.completion.item.selected.border.top = blue
c.colors.completion.item.selected.border.bottom = blue
c.colors.completion.match.fg = cyan

c.colors.statusbar.normal.bg = bg
c.colors.statusbar.normal.fg = fg
c.colors.statusbar.insert.bg = green
c.colors.statusbar.insert.fg = bg
c.colors.statusbar.command.bg = bg_alt
c.colors.statusbar.command.fg = fg
c.colors.statusbar.caret.bg = purple
c.colors.statusbar.caret.fg = bg
c.colors.statusbar.url.fg = fg
c.colors.statusbar.url.success.https.fg = green
c.colors.statusbar.url.hover.fg = cyan
c.colors.statusbar.url.error.fg = red

c.colors.tabs.bar.bg = bg
c.colors.tabs.odd.bg = bg
c.colors.tabs.odd.fg = fg_dim
c.colors.tabs.even.bg = bg
c.colors.tabs.even.fg = fg_dim
c.colors.tabs.selected.odd.bg = bg_alt
c.colors.tabs.selected.odd.fg = blue
c.colors.tabs.selected.even.bg = bg_alt
c.colors.tabs.selected.even.fg = blue
c.colors.tabs.indicator.start = blue
c.colors.tabs.indicator.stop = green
c.colors.tabs.indicator.error = red

c.colors.hints.bg = yellow
c.colors.hints.fg = bg
c.colors.hints.match.fg = red

c.colors.messages.error.bg = red
c.colors.messages.error.fg = bg
c.colors.messages.warning.bg = yellow
c.colors.messages.warning.fg = bg
c.colors.messages.info.bg = bg_alt
c.colors.messages.info.fg = fg

# --- Extra Q100 QWERTY-friendly bindings ---
# Quick tab bar toggle if you want even more screen or to peek at tabs
config.bind("xt", "config-cycle tabs.show always multiple never")
config.bind("xs", "config-cycle statusbar.show always in-mode")
