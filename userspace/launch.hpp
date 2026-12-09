// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// What every runtime module sees of a launch, and what a module provides.
#include <filesystem>
#include <string>
#include <vector>
#include <sys/types.h>
#include "modules/gpu/gpu_launch.hpp"
struct Launch {
    std::filesystem::path root;  // This version's installation directory.
    const gpuLaunch::Plan &gpu;  // The render GPU, already applied to the environment.
    bool steam;                  // --steam: start the Steam client.
    std::filesystem::path self;  // This launcher.
    std::vector<char *> &command; // The wrapped command, null-terminated; a module may edit it.
};
struct Runtime {
    const char *id;
    bool (*claims)(const Launch &);    // Is this launch for this runtime?
    // Environment before the command runs; returns the PID of a companion
    // service it started for this launch, else 0.
    pid_t (*prepare)(const Launch &);
    std::string (*installed)();        // Installation directory, or empty.
};
