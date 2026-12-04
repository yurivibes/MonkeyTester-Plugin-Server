cmake_minimum_required(VERSION 3.16)

# Firmware version: /info.json "fw", the mDNS TXT record "fw" and the app
# description. Set explicitly so the hermetic (git-less) Nix build and a
# checkout give the same value.
set(PROJECT_VER "0.1.0")

# mDNS is the espressif/mdns managed component (esp-protocols), not part
# of ESP-IDF 5.x. The build is offline (IDF_COMPONENT_MANAGER=0), so the
# flake vendors it (fetchFromGitHub, pinned tag + hash) and points
# MDNS_COMPONENT_DIR at its components/mdns. `nix develop` sets it too.
if(DEFINED ENV{MDNS_COMPONENT_DIR})
    list(APPEND EXTRA_COMPONENT_DIRS "$ENV{MDNS_COMPONENT_DIR}")
elseif(EXISTS "${CMAKE_CURRENT_LIST_DIR}/components/mdns")
    # (a local checkout of esp-protocols' components/mdns; picked up by
    # the default components/ search path)
else()
    message(FATAL_ERROR
        "mdns component not found: set MDNS_COMPONENT_DIR to "
        "esp-protocols/components/mdns (nix develop / nix build do this)")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32_server)
