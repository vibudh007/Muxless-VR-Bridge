// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Monado, two ways:
// - The service itself, or Envision, wrapped as `wmr-gpu-bridge monado-service`
//   or `wmr-gpu-bridge envision`: the service carries the bridge, and while it
//   runs Monado is the active runtime the standard way, so games need nothing.
// - A game wrapped as `wmr-gpu-bridge %command%` while no SteamVR session runs:
//   the launcher starts monado-service under the bridge (unless one already
//   serves) as the game's companion, which stops with the game, and points the
//   game at Monado for each architecture it may load.
// Monado itself is used as installed.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../launch.hpp"
#include "../../modules/paths.hpp"
#include "../../modules/process.hpp"
#include "../../modules/published.hpp"
#include "../../third_party/nlohmann/json.hpp"
namespace monado {
namespace fs = std::filesystem;

inline fs::path dataHome() { return paths::xdg("XDG_DATA_HOME", paths::home() / ".local/share"); }
inline fs::path runtimeDir() { return paths::xdg("XDG_RUNTIME_DIR", "/run/user/" + std::to_string(getuid())); }

// Visits each entry of a colon-separated directory list.
template <class Visit> void eachDir(std::string_view list, Visit visit) {
    while (!list.empty()) {
        const auto end = std::min(list.find(':'), list.size());
        if (end)
            visit(fs::path(list.substr(0, end)));
        list.remove_prefix(std::min(end + 1, list.size()));
    }
}

// monado-service on PATH, else the newest Envision profile's build.
inline fs::path service() {
    fs::path found;
    if (const char *path = getenv("PATH"))
        eachDir(path, [&](const fs::path &dir) {
            if (found.empty() && !access((dir / "monado-service").c_str(), X_OK))
                found = dir / "monado-service";
        });
    if (!found.empty())
        return found;
    fs::path newest;
    fs::file_time_type time{};
    std::error_code ec;
    for (const auto &prefix : fs::directory_iterator(dataHome() / "envision/prefixes", ec)) {
        const auto candidate = prefix.path() / "bin/monado-service";
        if (const auto written = fs::last_write_time(candidate, ec); !ec && !access(candidate.c_str(), X_OK) && written > time)
            newest = candidate, time = written;
    }
    return newest;
}

inline std::string socketPath() { return (runtimeDir() / "monado_comp_ipc").string(); }

// The service's own install describes its client.
inline fs::path ownManifest(const fs::path &binary) {
    return binary.parent_path().parent_path() / "share/openxr/1/openxr_monado.json";
}

// OpenXR loads a runtime's client library into each app, so an app needs a
// Monado client of its own architecture. Manifests are read in order: the
// service's own, installed runtimes (openxr/1/*.json in the XDG data dirs),
// then active registrations (openxr/1/active_runtime*.json in the XDG config
// dirs); user dirs come before system ones. The first client found for an
// architecture is used.
struct Client {
    const char *platform; // The architecture, as the dynamic loader's $PLATFORM names it.
    fs::path library;
    fs::path manifest; // The manifest that names it.
};

// A library's architecture, or null.
inline const char *platform(const fs::path &library) {
    char header[20]{};
    std::ifstream(library, std::ios::binary).read(header, sizeof header);
    if (std::memcmp(header, "\177ELF", 4) || header[5] != 1) // Little-endian ELF.
        return nullptr;
    switch (uint8_t(header[18]) | uint8_t(header[19]) << 8) {
    case 62: return "x86_64";
    case 3: return "i686";
    case 183: return "aarch64";
    }
    return nullptr;
}

// A Monado manifest's client libraries. Multiarch manifests name each
// architecture's directory with $LIB or $PLATFORM, so every expansion is a
// candidate; a bare library name is left to each loader's search.
inline std::vector<std::string> libraries(const fs::path &manifest) {
    try {
        const auto runtime = nlohmann::json::parse(paths::read(manifest)).at("runtime");
        const fs::path library = runtime.at("library_path").get<std::string>();
        if (runtime.value("name", "").rfind("Monado", 0) || !library.has_parent_path())
            return {};
        std::vector<std::string> found{
            library.is_absolute() ? library : (fs::canonical(manifest).parent_path() / library).lexically_normal()};
        const std::pair<std::string_view, std::vector<std::string_view>> tokens[] = {
            {"$LIB", {"lib64", "lib", "lib32", "lib/x86_64-linux-gnu", "lib/i386-linux-gnu", "lib/aarch64-linux-gnu"}},
            {"$PLATFORM", {"x86_64", "i686", "aarch64"}}};
        for (const auto &[token, values] : tokens)
            for (size_t i = 0; i < found.size();)
                if (const auto at = found[i].find(token); at == std::string::npos)
                    ++i;
                else {
                    const auto pattern = found[i];
                    found.erase(found.begin() + i);
                    for (const auto value : values)
                        found.push_back(pattern.substr(0, at) + std::string(value) + pattern.substr(at + token.size()));
                }
        return found;
    } catch (const std::exception &) {
        return {};
    }
}

inline std::vector<Client> clients(const fs::path &binary) {
    std::vector<fs::path> manifests{ownManifest(binary)};
    const auto scan = [&](const fs::path &dir, std::string_view prefix) {
        std::error_code ec;
        for (fs::directory_iterator entry(dir / "openxr/1", ec), end; !ec && entry != end; entry.increment(ec))
            if (const auto name = entry->path().filename().string();
                !name.rfind(prefix, 0) && name.size() > 5 && !name.compare(name.size() - 5, 5, ".json"))
                manifests.push_back(entry->path());
    };
    const auto search = [&](const char *home, const fs::path &fallback, const char *system, const char *defaults,
                            std::string_view prefix) {
        scan(paths::xdg(home, fallback), prefix);
        const char *dirs = getenv(system);
        eachDir(dirs && *dirs ? dirs : defaults, [&](const fs::path &dir) { scan(dir, prefix); });
    };
    search("XDG_DATA_HOME", dataHome(), "XDG_DATA_DIRS", "/usr/local/share:/usr/share", "");
    search("XDG_CONFIG_HOME", paths::home() / ".config", "XDG_CONFIG_DIRS", "/etc/xdg", "active_runtime");
    std::vector<Client> found;
    for (const auto &manifest : manifests)
        for (const auto &library : libraries(manifest))
            if (const char *arch = platform(library);
                arch && std::none_of(found.begin(), found.end(), [&](const Client &c) { return !std::strcmp(c.platform, arch); }))
                found.push_back({arch, library, manifest});
    return found;
}

inline fs::path clientDir() { return runtimeDir() / "muxless-vr-bridge/openxr"; }

// One manifest for every architecture. It names the client library without a
// path; the bridge's directory for each architecture holds only that
// architecture's client and leads LD_LIBRARY_PATH, so each process's dynamic
// loader finds its own (skipping the other classes), and pressure-vessel
// imports each architecture's the same way.
inline fs::path combined(const std::vector<Client> &clients) {
    const auto dir = clientDir();
    const auto staged = [unique = "." + std::to_string(getpid())](const fs::path &path) { return path.string() + unique; };
    fs::create_directories(dir);
    for (const auto &entry : fs::directory_iterator(dir))
        if (entry.is_directory() && std::none_of(clients.begin(), clients.end(), [&](const Client &c) {
                return entry.path().filename() == c.platform;
            }))
            fs::remove_all(entry.path());
    for (const auto &client : clients) {
        const auto link = dir / client.platform / "libopenxr_monado.so";
        fs::create_directories(link.parent_path());
        fs::remove(staged(link));
        fs::create_symlink(client.library, staged(link));
        fs::rename(staged(link), link);
    }
    const auto manifest = dir / "openxr_monado.json";
    if (!(std::ofstream(staged(manifest)) << nlohmann::json{
              {"file_format_version", "1.0.0"},
              {"runtime", {{"name", "Monado"}, {"library_path", "libopenxr_monado.so"}}}}))
        throw std::runtime_error("cannot write " + staged(manifest));
    fs::rename(staged(manifest), manifest);
    return manifest;
}

// The OpenVR-on-OpenXR layer OpenVR games load: xrizer first (it tracks newer
// OpenVR interfaces), then OpenComposite. A root holds bin/linux64/vrclient.so
// and, for 32-bit games, bin/vrclient.so.
inline fs::path layer() {
    const auto data = dataHome();
    std::error_code ec;
    // The system locations are Envision's, so both pick the same layer.
    for (const fs::path &root : {data / "xrizer", fs::path("/opt/xrizer"), fs::path("/usr/lib64/xrizer/runtime"),
                                 fs::path("/usr/lib/xrizer/runtime"), fs::path("/usr/lib64/xrizer"),
                                 fs::path("/usr/lib/xrizer"), data / "opencomposite",
                                 fs::path("/opt/opencomposite"), fs::path("/usr/lib64/opencomposite/runtime"),
                                 fs::path("/usr/lib/opencomposite/runtime")})
        if (fs::exists(root / "bin/linux64/vrclient.so", ec))
            return root;
    return {};
}

// The manifest the game's OpenXR loader uses: one covering every client found,
// else the service's own, which serves its architecture only.
inline fs::path manifest(const fs::path &binary, const std::vector<Client> &found) {
    try {
        if (!found.empty())
            return combined(found);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Muxless VR Bridge: cannot combine the Monado clients (%s); using the service's own\n",
                     error.what());
    }
    std::error_code ec;
    return fs::exists(ownManifest(binary), ec) ? ownManifest(binary) : fs::path{};
}

// What games of each architecture can reach, for --doctor and the run log.
inline std::string coverage(const std::vector<Client> &found, const fs::path &openvr) {
    std::string text = "OpenXR clients:";
    for (const auto &client : found)
        text += std::string(" ") + client.platform;
    std::error_code ec;
    return text + (found.empty() ? " none" : "") + "; OpenVR layer: " +
           (openvr.empty() ? "none" : openvr.string() + (fs::exists(openvr / "bin/vrclient.so", ec) ? "" : " (64-bit only)"));
}

inline bool steamvrSession() { return !process::ids("vrserver").empty() || !process::ids("vrcompositor").empty(); }

// The service, or Envision, which starts it with its own environment.
inline bool serviceLaunch(const Launch &l) {
    const auto name = fs::path(l.command[0]).filename();
    return name == "monado-service" || name == "envision";
}

inline bool claims(const Launch &l) {
    try {
        return !l.steam && (serviceLaunch(l) || (!steamvrSession() && !service().empty()));
    } catch (const std::exception &) {
        return false;
    }
}

// systemd's monado.socket starts the service on the first connection, outside
// the bridge.
inline bool socketActivated() {
    std::error_code ec;
    for (const fs::path &dir : {paths::xdg("XDG_CONFIG_HOME", paths::home() / ".config") / "systemd/user",
                                fs::path("/etc/systemd/user")})
        if (fs::exists(dir / "sockets.target.wants/monado.socket", ec))
            return true;
    return false;
}

// A service the launcher did not start shows nothing on a muxless headset
// unless the bridge is active in it, so say how to fix that.
inline void checkRunning() {
    bool running = false;
    process::each("monado-service", [&](const fs::path &dir) {
        running = true;
        std::ifstream environment(dir / "environ", std::ios::binary);
        bool bridged = false;
        for (std::string variable; std::getline(environment, variable, '\0');)
            bridged |= variable == "V3_ENABLE_LAYER=1";
        if (!bridged)
            std::fprintf(stderr, "Muxless VR Bridge: monado-service (PID %s) runs without the bridge; stop it and "
                                 "relaunch the game so the bridge starts Monado, or start Envision as "
                                 "'wmr-gpu-bridge envision'\n",
                         dir.filename().c_str());
    });
    if (!running)
        std::fprintf(stderr, "Muxless VR Bridge: the Monado socket is held but no monado-service runs (systemd's "
                             "monado.socket?); a service it starts runs without the bridge. Disable it with: "
                             "systemctl --user disable --now monado.socket\n");
}

// WMR hand tracking aborts the service when its models are missing: leave it
// off then, unless the user (or Envision's settings) chose.
inline void handTracking() {
    std::error_code ec;
    if (!getenv("WMR_HANDTRACKING") && !fs::exists(dataHome() / "monado/hand-tracking-models", ec))
        setenv("WMR_HANDTRACKING", "0", 1);
}

// A Samsung Odyssey or Odyssey+ (one USB identity) is connected.
inline bool samsungOdyssey() {
    std::error_code ec;
    for (fs::directory_iterator entry("/sys/bus/usb/devices", ec), end; !ec && entry != end; entry.increment(ec))
        if (paths::read(entry->path() / "idVendor").rfind("04e8", 0) == 0 &&
            paths::read(entry->path() / "idProduct").rfind("7312", 0) == 0)
            return true;
    return false;
}

// Built from the headset's factory data alone, Monado's tracker allows the IMU
// bias to drift a hundred times too freely, and position runs away. Basalt
// ships a profile tuned on an Odyssey+; Samsung headsets track with it unless
// the user chose a tracker config.
inline void tracking(const fs::path &binary) {
    try {
        if (getenv("SLAM_CONFIG") || !samsungOdyssey())
            return;
        std::error_code ec;
        for (const auto &dir : {binary.parent_path().parent_path() / "share/basalt", fs::path("/usr/share/basalt")}) {
            const auto calibration = dir / "msdmo_calib.json", settings = dir / "msdmo_config.json";
            if (!fs::exists(calibration, ec) || !fs::exists(settings, ec))
                continue;
            const auto config = runtimeDir() / "muxless-vr-bridge/basalt-odyssey.toml";
            const auto staged = config.string() + "." + std::to_string(getpid());
            fs::create_directories(config.parent_path());
            if (!(std::ofstream(staged) << "show-gui=0\ncam-calib=" << calibration << "\nconfig-path=" << settings
                                        << "\nmarg-data=\"\"\nprint-queue=0\nuse-double=0\ndeterministic=0\nnum-threads=1\n"))
                throw std::runtime_error("cannot write " + staged);
            fs::rename(staged, config);
            setenv("SLAM_CONFIG", config.c_str(), 1);
            std::fprintf(stderr, "Muxless VR Bridge: Monado tracks with Basalt's Odyssey+ profile (%s)\n", dir.c_str());
            return;
        }
        std::fprintf(stderr, "Muxless VR Bridge: Basalt's Odyssey+ profile (share/basalt/msdmo_*.json) is missing; "
                             "Monado's position tracking will drift away\n");
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Muxless VR Bridge: cannot set Monado's tracker profile (%s)\n", e.what());
    }
}

// Starts monado-service with this environment; returns its PID, or 0.
inline pid_t start(const fs::path &binary, const std::string &socketFile) {
    tracking(binary);
    const pid_t launcher = getpid(), child = fork();
    if (child < 0)
        return 0;
    if (!child) {
        // Stop with the launcher however it ends.
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != launcher)
            _exit(0);
        setsid();
        // monado-service polls stdin: a pipe whose writer it holds itself
        // never ends and never delivers input.
        if (int keep[2]; !pipe(keep))
            dup2(keep[0], STDIN_FILENO);
        handTracking();
        execl(binary.c_str(), binary.c_str(), nullptr);
        _exit(127);
    }
    // The socket appears early; clients wait in its backlog until setup ends.
    for (int i = 0; i < 300 && !process::listening(socketFile); ++i) {
        if (waitpid(child, nullptr, WNOHANG) == child) {
            std::fprintf(stderr, "Muxless VR Bridge: monado-service exited during startup; see its lines above\n");
            return 0;
        }
        usleep(50'000);
    }
    return child;
}

inline void addPath(const char *variable, const std::string &value, bool front = false) {
    const char *current = getenv(variable);
    const std::string rest = current && *current ? current : "";
    setenv(variable, (rest.empty() ? value : front ? value + ":" + rest : rest + ":" + value).c_str(), 1);
}

// Monado as the active runtime while the service launch runs: for each
// architecture with a client (active_runtime.<arch>.json, which OpenXR loaders
// prefer over active_runtime.json, so SteamVR's and Envision's own entry stays
// as it is), and as OpenVR's first runtime through the OpenVR layer.
inline bool publish(const fs::path &binary, const fs::path &command) {
    const auto found = clients(binary);
    std::vector<std::pair<fs::path, published::State>> changes;
    const auto config = paths::xdg("XDG_CONFIG_HOME", paths::home() / ".config");
    for (const auto &client : found)
        changes.push_back({config / "openxr/1" / ("active_runtime." + std::string(client.platform) + ".json"),
                           published::symlink(client.manifest)});
    const auto openvr = layer();
    const auto registry = config / "openvr/openvrpaths.vrpath";
    try {
        std::error_code ec;
        auto entries = fs::exists(registry, ec) ? nlohmann::json::parse(paths::read(registry)) : nlohmann::json::object();
        auto runtimes = nlohmann::json::array({openvr.string()});
        for (const auto &entry : entries.value("runtime", nlohmann::json::array()))
            if (entry != openvr.string())
                runtimes.push_back(entry);
        entries["runtime"] = runtimes;
        entries.emplace("jsonid", "vrpathreg");
        entries.emplace("version", 1);
        if (!openvr.empty())
            changes.push_back({registry, published::content(entries.dump(1, '\t'))});
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Muxless VR Bridge: %s is unreadable (%s); OpenVR games are not pointed at Monado\n",
                     registry.c_str(), e.what());
    }
    if (!published::apply(changes)) {
        std::fprintf(stderr, "Muxless VR Bridge: another bridged Monado is published; this one is not\n");
        return false;
    }
    std::fprintf(stderr, "Muxless VR Bridge: Monado is the active runtime until %s exits (%s)\n",
                 command.filename().c_str(), coverage(found, openvr).c_str());
    return true;
}

inline Prepared prepare(const Launch &l) {
    const auto binary = service();
    if (serviceLaunch(l)) {
        handTracking();
        tracking(binary);
        return {0, publish(binary, l.command[0])};
    }
    const auto socketFile = socketPath();
    Prepared prepared;
    pid_t &companion = prepared.companion;
    if (process::listening(socketFile)) {
        std::fprintf(stderr, "Muxless VR Bridge: using the running monado-service\n");
        checkRunning();
    } else if ((companion = start(binary, socketFile)))
        std::fprintf(stderr, "Muxless VR Bridge: started %s\n", binary.c_str());
    // The rest is the game's environment only; the service already has its own.
    // Steam's runtime container sees the host's /usr under /run/host and
    // shares home; elsewhere a host path has no meaning there.
    const auto entry = std::find_if(l.command.begin(), l.command.end() - 1,
                                    [](char *a) {
                                        constexpr std::string_view name = "_v2-entry-point";
                                        const std::string_view arg = a;
                                        return arg.size() >= name.size() && arg.substr(arg.size() - name.size()) == name;
                                    });
    const auto boundary = std::find_if(entry, l.command.end() - 1, [](char *a) { return !std::strcmp(a, "--"); });
    const bool container = entry != l.command.end() - 1;
    const auto visible = [&](const fs::path &host) -> std::string {
        return container && !host.string().rfind("/usr/", 0) ? "/run/host" + host.string() : host.string();
    };
    // The container shares home and the host's /usr; the hop must be one of them.
    const auto reachable = [&](const fs::path &host) {
        const auto home = paths::home().lexically_normal().string() + "/";
        return !host.string().rfind("/usr/", 0) || !host.string().rfind(home, 0);
    };
    const auto found = clients(binary);
    const auto openvr = layer();
    std::fprintf(stderr, "Muxless VR Bridge: Monado %s\n", coverage(found, openvr).c_str());
    // pressure-vessel imports, per architecture, the host's OpenXR runtime that
    // XR_RUNTIME_JSON names on the host side; inside, only the import loads, so
    // a hop at the container's entry drops the host path.
    const auto xr = getenv("XR_RUNTIME_JSON") ? fs::path{} : manifest(binary, found);
    if (xr.parent_path() == clientDir()) // The combined manifest: put its directories on the search path.
        for (auto client = found.rbegin(); client != found.rend(); ++client)
            addPath("LD_LIBRARY_PATH", (clientDir() / client->platform).string(), true);
    if (!xr.empty() && !container)
        setenv("XR_RUNTIME_JSON", xr.c_str(), 1);
    else if (!xr.empty() && boundary != l.command.end() - 1 && !reachable(l.self))
        std::fprintf(stderr, "Muxless VR Bridge: %s is outside home and /usr, where Steam's container cannot run it; "
                             "the game will not find Monado\n", l.self.c_str());
    else if (!xr.empty() && boundary != l.command.end() - 1) {
        static const std::string hop = visible(l.self);
        static char option[] = "--container-env", separator[] = "--";
        l.command.insert(boundary + 1, {const_cast<char *>(hop.c_str()), option, separator});
        setenv("XR_RUNTIME_JSON", xr.c_str(), 1);
        addPath("MUXLESS_HOST_ONLY_ENV", "XR_RUNTIME_JSON");
    }
    setenv("PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES", "1", 0);
    addPath("PRESSURE_VESSEL_FILESYSTEMS_RW", socketFile);
    if (!openvr.empty())
        setenv("VR_OVERRIDE", visible(openvr).c_str(), 0);
    return prepared;
}

inline std::string installed() {
    try {
        const auto binary = service();
        return binary.empty() ? std::string{}
                              : binary.string() + " (" + coverage(clients(binary), layer()) + ")" +
                                    (socketActivated() ? "; monado.socket is enabled: systemd would start Monado "
                                                         "without the bridge (systemctl --user disable --now monado.socket)"
                                                       : "");
    } catch (const std::exception &) {
        return {};
    }
}

inline constexpr Runtime runtime{"monado", claims, prepare, installed};
}
