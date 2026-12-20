FILE(GLOB app_sources
    "main_menu.cpp"
    "nav_handler.cpp"
    "services.cpp"
    "upload_queue.cpp"
    "services/*.cpp"
    "apps/*.cpp"
    "apps/agent/*.cpp"
    "core/*.cpp"
    "control/*.cpp"
    "tooling/*.cpp"
    "sfx/*.cpp"
    "ui/*.cpp"
    "scene/*.cpp"
    "widgets/*.cpp"
    "hal/*.cpp"
)

# Step 5C: The 8 mounted games ship as standalone .kapp packages (built via
# tools/build_kapp_games.py) and load art from /kami/assets.kres. Exclude their
# legacy built-in translation units from the main firmware image to reclaim >1 MiB Flash.
list(FILTER app_sources EXCLUDE REGEX
    "/(apps/(tennis|bowling|golf|dumb_flappy_bird|doodle_jump|pong|tetris|trex)_app\\.cpp|ui/golf_(render|draw|help)\\.cpp)$"
)

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "../include"
    EMBED_FILES "../certs/mozilla.bundle"
)
