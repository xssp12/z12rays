// Configuration: ~/.config/z12rays/z12rays.conf ($XDG_CONFIG_HOME respected), key=value lines, '#' comments.
//
//   app=BeamNG.drive.x64   the layer is active in processes whose executable name ends with this (repeatable)
//   rt_prepare=1           at game start: enable acceleration structures, ray queries and device addresses on the game's
//                          device and track its resources (needed for everything else)
//   rt_forward=1           at game start: ray-traced replacements for the game's forward shaders (glass, water, particles)
//   rt_module=1            live: load the ray-tracing module (libz12rays-rt.so next to the layer; reloaded when the file changes)
//   capture=N              live: a change to N > 0 writes the next N presented frames to ~/.cache/z12rays-capture/<time>/
//
// The ray-tracing module reads its own rt_* keys from the same file (modules/rt). Environment: Z12RAYS_ENABLE=1 forces the layer
// on, Z12RAYS_DISABLE=1 off.
#pragma once

#include "z12raysdefs.hpp"

#include <cstdint>
#include <string>

namespace z12rays {

struct Config {
    bool enabled{false};
    bool rtPrepare{true};
    bool rtForward{true};
    bool rtModule{true};
    uint32_t capture{0};
    std::string exe;   // this process's executable name
};

/// The configuration for this process (the file is read on every call).
Config loadConfig();

/// The configuration file's path.
std::string configPath();

/// Log to stderr with an "Z12RAYS:" prefix (and to the file Z12RAYS_LOG names, if set).
void log(const char* fmt, ...) Z12RAYS_PRINTF(1, 2);

}   // namespace z12rays
