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
// What a runtime set up for a launch beyond its environment.
struct Prepared {
    pid_t companion = 0; // A service started for this launch, stopped when the command ends.
    bool published = false; // Files changed while the command runs (modules/published.hpp).
};
struct Runtime {
    const char *id;
    bool (*claims)(const Launch &);    // Is this launch for this runtime?
    Prepared (*prepare)(const Launch &); // Environment and files before the command runs.
    std::string (*installed)();        // Installation directory, or empty.
};
