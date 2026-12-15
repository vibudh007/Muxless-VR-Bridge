// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Files a launch changes only while its command runs, such as a runtime's
// registration. Each change is recorded (with the launcher's PID) before it is
// made, and undone when the command ends; a later launch undoes the changes of
// a launcher that died. A file changed again since (by SteamVR, Envision or
// the user) is left as it is.
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <signal.h>
#include <unistd.h>
#include "paths.hpp"
#include "../third_party/nlohmann/json.hpp"
namespace published {
namespace fs = std::filesystem;

// A path's state: absent, a symlink (value is its target) or a file (its content).
struct State {
    bool exists = false, link = false;
    std::string value;
    bool operator==(const State &o) const { return exists == o.exists && link == o.link && value == o.value; }
};
inline State symlink(const fs::path &target) { return {true, true, target.string()}; }
inline State content(std::string text) { return {true, false, std::move(text)}; }

inline State observe(const fs::path &path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || !fs::exists(status))
        return {};
    if (fs::is_symlink(status))
        return symlink(fs::read_symlink(path, ec));
    return content(paths::read(path));
}

// Replaces the path in one rename, so a reader never sees a partial file.
inline void put(const fs::path &path, const State &state) {
    std::error_code ec;
    if (!state.exists) {
        fs::remove(path, ec);
        return;
    }
    const fs::path staged = path.string() + ".muxless-" + std::to_string(getpid());
    fs::remove(staged, ec);
    fs::create_directories(path.parent_path());
    if (state.link)
        fs::create_symlink(state.value, staged);
    else if (!(std::ofstream(staged, std::ios::binary) << state.value))
        throw std::runtime_error("cannot write " + staged.string());
    fs::rename(staged, path);
}

inline fs::path record() { return paths::state() / "published.json"; }
inline nlohmann::json toJson(const State &s) { return {{"exists", s.exists}, {"link", s.link}, {"value", s.value}}; }
inline State fromJson(const nlohmann::json &j) {
    return {j.at("exists").get<bool>(), j.at("link").get<bool>(), j.at("value").get<std::string>()};
}

// Undoes the recorded changes. Fails soft: an unreadable record is logged and kept.
inline void restore() {
    std::error_code ec;
    if (!fs::exists(record(), ec))
        return;
    try {
        const auto changes = nlohmann::json::parse(paths::read(record())); // Outlives the loop below.
        for (const auto &file : changes.at("files")) {
            const fs::path path = file.at("path").get<std::string>();
            if (observe(path) == fromJson(file.at("after")))
                put(path, fromJson(file.at("before")));
            else
                std::fprintf(stderr, "Muxless VR Bridge: %s changed since the bridge set it; left as it is\n", path.c_str());
        }
        fs::remove(record());
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Muxless VR Bridge: cannot restore the files in %s (%s)\n", record().c_str(), e.what());
    }
}

// Restores what a launcher that is gone left in place. True when a live
// launcher still holds its changes.
inline bool recover() {
    try {
        const auto pid = nlohmann::json::parse(paths::read(record())).at("pid").get<pid_t>();
        if (pid > 0 && (!kill(pid, 0) || errno == EPERM))
            return pid != getpid();
    } catch (const std::exception &) {
    }
    restore();
    return false;
}

// Makes the changes for this launcher's lifetime. False when another live
// launcher holds changes, or nothing could be recorded; nothing is changed then.
inline bool apply(const std::vector<std::pair<fs::path, State>> &changes) {
    if (recover())
        return false;
    nlohmann::json files = nlohmann::json::array();
    for (const auto &[path, after] : changes)
        if (const auto before = observe(path); !(before == after))
            files.push_back({{"path", path.string()}, {"before", toJson(before)}, {"after", toJson(after)}});
    if (files.empty())
        return true;
    try {
        fs::create_directories(record().parent_path());
        const fs::path staged = record().string() + "." + std::to_string(getpid());
        if (!(std::ofstream(staged) << nlohmann::json{{"pid", getpid()}, {"files", files}}.dump(1)))
            throw std::runtime_error("cannot write " + staged.string());
        fs::rename(staged, record());
        for (const auto &file : files)
            put(file["path"].get<std::string>(), fromJson(file["after"]));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Muxless VR Bridge: cannot publish (%s); undoing\n", e.what());
        restore();
        return false;
    }
}
}
