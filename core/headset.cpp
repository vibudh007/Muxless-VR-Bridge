// SPDX-License-Identifier: GPL-3.0-or-later
#include "headset.hpp"
#include "log.hpp"
#include "display-event.hpp"
#include "diag/wsi-trace.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <mutex>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <unistd.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

namespace v3 {
namespace {

struct Fd {
    int value{-1};
    ~Fd() { if (value >= 0) close(value); }
};

uint64_t eventCookie() {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

int drmFailureCode(int status) {
    const int error = status < -1 ? -status : errno;
    return error ? error : EIO;
}

[[noreturn]] void drmError(const char *operation, int status = -1) {
    throw std::system_error(drmFailureCode(status), std::generic_category(), operation);
}

void check(int status, const char *operation) {
    if (status)
        drmError(operation, status);
}

uint64_t monotonicNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

double refresh(const drmModeModeInfo &mode) {
    return double(mode.clock) * 1000 / mode.htotal / mode.vtotal / std::max(1u, unsigned(mode.vscan));
}

uint64_t readyTime(int fd) {
    if (fd < 0)
        return 0;
    sync_file_info info{};
    std::array<sync_fence_info, 16> fences{};
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) || info.status != 1 ||
        !info.num_fences || info.num_fences > fences.size())
        return 0;
    info.sync_fence_info = reinterpret_cast<uintptr_t>(fences.data());
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) || info.status != 1 || info.num_fences > fences.size())
        return 0;
    uint64_t ready{};
    for (uint32_t i = 0; i < info.num_fences; ++i)
        ready = std::max(ready, uint64_t(fences[i].timestamp_ns));
    return ready;
}

} // namespace

uint32_t headsetRefresh(const drmModeModeInfo &mode) {
    const uint64_t clocks = uint64_t(mode.htotal) * mode.vtotal;
    if (!mode.hdisplay || !mode.vdisplay || !clocks || !mode.clock || mode.vscan > 1 ||
        (mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_3D_MASK)))
        return 0;
    const auto millihertz = (uint64_t(mode.clock) * 1'000'000 + clocks / 2) / clocks;
    return millihertz <= UINT32_MAX ? static_cast<uint32_t>(millihertz) : 0;
}

bool sameHeadsetTiming(const drmModeModeInfo &a, const drmModeModeInfo &b) {
    return a.clock == b.clock && a.hdisplay == b.hdisplay && a.hsync_start == b.hsync_start &&
           a.hsync_end == b.hsync_end && a.htotal == b.htotal && a.hskew == b.hskew &&
           a.vdisplay == b.vdisplay && a.vsync_start == b.vsync_start && a.vsync_end == b.vsync_end &&
           a.vtotal == b.vtotal && a.vscan == b.vscan && a.flags == b.flags;
}

namespace {

struct Property {
    uint32_t id{};
    uint64_t value{};
};

struct AtomicProperties {
    uint32_t connectorCrtc{}, mode{}, active{}, planeCrtc{}, fb{}, fence{};
    uint32_t srcX{}, srcY{}, srcWidth{}, srcHeight{};
    uint32_t crtcX{}, crtcY{}, crtcWidth{}, crtcHeight{}, rotation{};
};

template<size_t N>
std::array<Property, N> properties(int fd, uint32_t object, uint32_t type,
                                   const std::array<const char *, N> &names) {
    const std::unique_ptr<drmModeObjectProperties, decltype(&drmModeFreeObjectProperties)> entries(
        drmModeObjectGetProperties(fd, object, type), drmModeFreeObjectProperties);
    std::array<Property, N> result{};
    if (!entries)
        return result;
    for (uint32_t i = 0; i < entries->count_props; ++i) {
        const std::unique_ptr<drmModePropertyRes, decltype(&drmModeFreeProperty)> detail(
            drmModeGetProperty(fd, entries->props[i]), drmModeFreeProperty);
        if (!detail)
            continue;
        for (size_t j = 0; j < N; ++j) {
            if (!std::strcmp(detail->name, names[j])) {
                result[j] = {detail->prop_id, entries->prop_values[i]};
                break;
            }
        }
    }
    return result;
}

struct PlaneCandidate {
    uint32_t crtc{}, plane{};
    AtomicProperties props;
    std::vector<uint32_t> formats;
    bool primary{};
};

struct ScanoutResources {
    std::vector<PlaneCandidate> candidates;
    bool modifiers{};
};

std::vector<uint32_t> linearFormats(int fd, const drmModePlane &plane, const Property &inFormats,
                                    bool modifiers) {
    if (!modifiers) {
        if (!plane.count_formats)
            return {};
        return {plane.formats, plane.formats + plane.count_formats};
    }
    if (!inFormats.value)
        return {};
    const std::unique_ptr<drmModePropertyBlobRes, decltype(&drmModeFreePropertyBlob)> blob(
        drmModeGetPropertyBlob(fd, static_cast<uint32_t>(inFormats.value)), drmModeFreePropertyBlob);
    if (!blob || !blob->data || blob->length < sizeof(drm_format_modifier_blob))
        return {};
    const auto &header = *static_cast<const drm_format_modifier_blob *>(blob->data);
    const auto fits = [&](uint32_t offset, uint32_t count, size_t stride) {
        return offset >= sizeof(header) && offset <= blob->length &&
               count <= (blob->length - offset) / stride;
    };
    if (!fits(header.formats_offset, header.count_formats, sizeof(uint32_t)) ||
        !fits(header.modifiers_offset, header.count_modifiers, sizeof(drm_format_modifier)))
        return {};
    std::vector<uint32_t> formats;
    drmModeFormatModifierIterator iterator{};
    while (drmModeFormatModifierBlobIterNext(blob.get(), &iterator)) {
        if (iterator.mod == DRM_FORMAT_MOD_LINEAR)
            formats.push_back(iterator.fmt);
    }
    return formats;
}

ScanoutResources scanoutResources(int fd, uint32_t connector, const drmModeModeInfo *timing) {
    check(drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1), "Enable leased DRM planes");
    check(drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1), "Enable leased DRM atomic access");
    uint64_t modifiers{};
    check(drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &modifiers), "Query DRM framebuffer modifiers");
    const std::unique_ptr<drmModeConnector, decltype(&drmModeFreeConnector)> con(
        drmModeGetConnectorCurrent(fd, connector), drmModeFreeConnector);
    if (!con)
        drmError("Query leased DRM connector");
    if (con->connection != DRM_MODE_CONNECTED)
        throw std::runtime_error("Leased DRM connector " + std::to_string(connector) + " is not connected");
    if (timing && (con->count_modes <= 0 ||
        !std::any_of(con->modes, con->modes + con->count_modes, [&](const drmModeModeInfo &mode) {
            return sameHeadsetTiming(mode, *timing);
        })))
        throw std::runtime_error("The leased connector no longer advertises the selected DRM timing");
    const std::unique_ptr<drmModeRes, decltype(&drmModeFreeResources)> resources(
        drmModeGetResources(fd), drmModeFreeResources);
    if (!resources)
        drmError("Query leased DRM CRTC resources");
    const std::unique_ptr<drmModePlaneRes, decltype(&drmModeFreePlaneResources)> planes(
        drmModeGetPlaneResources(fd), drmModeFreePlaneResources);
    if (!planes)
        drmError("Query leased DRM plane resources");
    const auto [connectorCrtc] = properties(fd, connector, DRM_MODE_OBJECT_CONNECTOR,
                                           std::array{"CRTC_ID"});
    if (!connectorCrtc.id)
        throw std::runtime_error("Leased DRM connector is missing atomic CRTC_ID");
    uint32_t possible{};
    for (int i = 0; i < con->count_encoders; ++i) {
        const std::unique_ptr<drmModeEncoder, decltype(&drmModeFreeEncoder)> encoder(
            drmModeGetEncoder(fd, con->encoders[i]), drmModeFreeEncoder);
        if (encoder)
            possible |= encoder->possible_crtcs;
    }
    ScanoutResources result;
    result.modifiers = modifiers != 0;
    for (uint32_t j = 0; j < planes->count_planes; ++j) {
        const std::unique_ptr<drmModePlane, decltype(&drmModeFreePlane)> candidate(
            drmModeGetPlane(fd, planes->planes[j]), drmModeFreePlane);
        if (!candidate || !(candidate->possible_crtcs & possible))
            continue;
        const auto values = properties(fd, candidate->plane_id, DRM_MODE_OBJECT_PLANE,
            std::array{"CRTC_ID", "FB_ID", "IN_FENCE_FD", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                       "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "type", "IN_FORMATS", "rotation"});
        if (!std::all_of(values.begin(), values.begin() + 12, [](const Property &prop) { return prop.id; }) ||
            values[11].value == DRM_PLANE_TYPE_CURSOR)
            continue;
        const auto formats = linearFormats(fd, *candidate, values[12], result.modifiers);
        if (formats.empty())
            continue;
        for (int i = 0; i < std::min(resources->count_crtcs, 32); ++i) {
            if (!((candidate->possible_crtcs & possible) & (1u << i)))
                continue;
            const auto crtc = resources->crtcs[i];
            const auto [mode, active] = properties(fd, crtc, DRM_MODE_OBJECT_CRTC,
                                                   std::array{"MODE_ID", "ACTIVE"});
            if (!mode.id || !active.id)
                continue;
            const auto [planeCrtc, fb, fence, srcX, srcY, srcW, srcH, crtcX, crtcY, crtcW, crtcH,
                        type, inFormats, rotation] = values;
            result.candidates.push_back({crtc, candidate->plane_id,
                {connectorCrtc.id, mode.id, active.id, planeCrtc.id, fb.id, fence.id,
                 srcX.id, srcY.id, srcW.id, srcH.id, crtcX.id, crtcY.id, crtcW.id, crtcH.id, rotation.id},
                formats, type.value == DRM_PLANE_TYPE_PRIMARY});
        }
    }
    if (result.candidates.empty())
        throw std::runtime_error("Leased DRM connector has no atomic CRTC and plane with linear formats and IN_FENCE_FD");
    std::stable_partition(result.candidates.begin(), result.candidates.end(),
                          [](const PlaneCandidate &candidate) { return candidate.primary; });
    return result;
}

} // namespace

std::vector<uint32_t> headsetLinearFormats(int leaseFd, uint32_t connectorId) {
    auto resources = scanoutResources(leaseFd, connectorId, nullptr);
    std::vector<uint32_t> result;
    for (const auto &candidate : resources.candidates)
        result.insert(result.end(), candidate.formats.begin(), candidate.formats.end());
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

struct HeadsetPresenter::Impl {
    struct Slot {
        uint32_t gem{}, fb{};
        uint64_t point{}, finished{};
    };
    struct Flip {
        int slot{-1};
        uint64_t frameId{}, submittedNs{};
        int fence{-1};
    };
    struct VblankRequest {
        std::shared_ptr<DisplayEvent> event;
        uint64_t deadline{};
    };
    AtomicProperties props;
    ScanoutResources resources;

    Fd drm, stop, timer;
    uint32_t connector{}, crtc{}, plane{}, modeBlob{}, format{};
    drmModeModeInfo mode{};
    uint32_t refreshNs{};
    std::array<Slot, 4> slots{};
    uint32_t count{};
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::thread reader;
    const uint64_t flipCookie{eventCookie()};
    bool active{}, lost{}, retiring{}, stopping{}, keepScanout{}, traceReady{};
    int displayed{-1};
    Flip pending;
    std::vector<DesktopFeedback> feedback;
    uint64_t generation{};
    std::unordered_map<uint64_t, VblankRequest> vblanks;
    mutable bool haveBase{};
    mutable uint64_t baseSequence{};
    uint64_t copyPeakNs{};
    // Lean-log summary: flips and repeated vblanks (no new frame) per period.
    uint64_t summaryStartNs{}, lastFlipNs{};
    uint32_t summaryFlips{}, summaryRepeats{}, lastFlipSequence{};
    // Deadline of the latest signalled event and the highest count reported:
    // the counter agrees with fired events and never steps back as the lead moves.
    uint64_t latchedNs{};
    mutable uint64_t lastSequence{};

    ~Impl();
    void open(int leaseFd, uint32_t id, const drmModeModeInfo &);
    void select(uint32_t fb, uint32_t fourcc);
    int commit(uint32_t fb, int fence, uint32_t flags, bool setMode, bool disable = false);
    void removeFramebuffer(Slot &) noexcept;
    void clear(Slot &) noexcept;
    void disable() noexcept;
    void stopReader();
    void readEvents();
    void flipped(uint32_t sequence, uint64_t timestamp) noexcept;
    void signalDue() noexcept;
    void armTimer() noexcept;
    void cancelVblanks() noexcept;

    // One line every 10 s while frames flow: counters only on each flip.
    void summarize(uint32_t sequence, uint64_t timestamp) noexcept {
        constexpr uint64_t periodNs = 10'000'000'000, pauseNs = 1'000'000'000;
        const auto report = [&] {
            if (summaryFlips > 1)
                muxlessLog::line("wmr-v3: headset summary flips=%u repeated_vblanks=%u copy_peak_us=%llu\n",
                                 summaryFlips - 1, summaryRepeats, static_cast<unsigned long long>(copyPeakNs / 1000));
        };
        // The flip completing a modeset reports no time.
        if (!timestamp)
            return;
        // A pause (the runtime's standby, a stalled producer) is reported on
        // its own so it never reads as repeated frames.
        if (summaryFlips && timestamp - lastFlipNs > pauseNs) {
            report();
            muxlessLog::line("wmr-v3: headset received no frames for %.1f s\n", double(timestamp - lastFlipNs) / 1e9);
            summaryFlips = 0;
        }
        if (!summaryFlips) {
            summaryFlips = 1;
            summaryRepeats = 0;
            summaryStartNs = lastFlipNs = timestamp;
            lastFlipSequence = sequence;
            return;
        }
        ++summaryFlips;
        summaryRepeats += sequence - lastFlipSequence - 1;
        lastFlipSequence = sequence;
        lastFlipNs = timestamp;
        if (timestamp - summaryStartNs < periodNs)
            return;
        report();
        summaryFlips = 1;
        summaryRepeats = 0;
        summaryStartNs = timestamp;
    }

    // The compositor sees a display that latches when the headset copy must
    // already have finished: the CRTC vblank minus the recent copy peak and the
    // scanout latch margin. Without a copy measurement it is the CRTC vblank.
    uint64_t leadNs() const {
        constexpr uint64_t latchMarginNs = 500'000;
        return copyPeakNs ? std::min<uint64_t>(copyPeakNs + latchMarginNs, refreshNs / 2) : 0;
    }
    void fail() noexcept {
        lost = true;
        cancelVblanks();
        changed.notify_all();
    }

    template<class Predicate>
    void wait(std::unique_lock<std::mutex> &lock, uint64_t timeout, Predicate done) {
        if (timeout == UINT64_MAX)
            changed.wait(lock, done);
        else if (timeout)
            changed.wait_for(lock, std::chrono::nanoseconds(std::min(timeout, uint64_t(INT64_MAX / 2))), done);
    }
};

void HeadsetPresenter::Impl::open(int leaseFd, uint32_t id, const drmModeModeInfo &timing) {
    drm.value = fcntl(leaseFd, F_DUPFD_CLOEXEC, 0);
    if (drm.value < 0)
        drmError("Duplicate headset lease");
    connector = id;
    const auto *trace = std::getenv("V3_TRACE");
    const auto *copyTrace = std::getenv("V3_COPY_TIMING");
    traceReady = (trace && *trace) || (copyTrace && *copyTrace);
    if (!headsetRefresh(timing))
        throw std::runtime_error("Cannot use the selected DRM mode for headset pacing");
    mode = timing;
    const auto period = std::llround(1'000'000'000 / refresh(mode));
    if (period <= 0 || period > UINT32_MAX)
        throw std::runtime_error("Selected DRM mode period is outside the headset timer range");
    refreshNs = static_cast<uint32_t>(period);
    resources = scanoutResources(drm.value, connector, &mode);
    uint64_t monotonic{};
    check(drmGetCap(drm.value, DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic), "Query DRM event clock");
    if (!monotonic)
        throw std::runtime_error("The headset lease lacks monotonic flip timestamps");
    check(drmModeCreatePropertyBlob(drm.value, &mode, sizeof(mode), &modeBlob), "Create headset mode blob");
    stop.value = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (stop.value < 0)
        drmError("Create headset event stop descriptor");
    timer.value = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (timer.value < 0)
        drmError("Create headset vblank timer");
}

void HeadsetPresenter::Impl::select(uint32_t fb, uint32_t fourcc) {
    int lastError{};
    for (const auto &candidate : resources.candidates) {
        if (std::find(candidate.formats.begin(), candidate.formats.end(), fourcc) == candidate.formats.end())
            continue;
        crtc = candidate.crtc;
        plane = candidate.plane;
        props = candidate.props;
        const int result = commit(fb, -1, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, true);
        if (!result) {
            try {
                reader = std::thread([this] { readEvents(); });
            } catch (...) {
                plane = crtc = 0;
                throw;
            }
            return;
        }
        lastError = drmFailureCode(result);
        if (lastError != EINVAL && lastError != ERANGE && lastError != ENOSPC && lastError != EOPNOTSUPP)
            break;
    }
    plane = crtc = 0;
    if (lastError)
        throw std::system_error(lastError, std::generic_category(),
                                "Test headset mode and framebuffer on leased planes");
    throw std::runtime_error("No leased DRM plane accepts the selected linear framebuffer format");
}

int HeadsetPresenter::Impl::commit(uint32_t fb, int fence, uint32_t flags, bool setMode, bool disable) {
    const std::unique_ptr<drmModeAtomicReq, decltype(&drmModeAtomicFree)> request(
        drmModeAtomicAlloc(), drmModeAtomicFree);
    if (!request)
        return -ENOMEM;
    const auto add = [&](uint32_t object, uint32_t prop, uint64_t value) {
        const int status = drmModeAtomicAddProperty(request.get(), object, prop, value);
        if (status < 0)
            drmError("Add headset atomic property", status);
    };
    if (setMode || disable) {
        add(connector, props.connectorCrtc, disable ? 0 : crtc);
        add(crtc, props.mode, disable ? 0 : modeBlob);
        add(crtc, props.active, disable ? 0 : 1);
        add(plane, props.planeCrtc, disable ? 0 : crtc);
    }
    if (setMode && !disable) {
        add(plane, props.srcX, 0);
        add(plane, props.srcY, 0);
        add(plane, props.srcWidth, uint64_t(mode.hdisplay) << 16);
        add(plane, props.srcHeight, uint64_t(mode.vdisplay) << 16);
        add(plane, props.crtcX, 0);
        add(plane, props.crtcY, 0);
        add(plane, props.crtcWidth, mode.hdisplay);
        add(plane, props.crtcHeight, mode.vdisplay);
        if (props.rotation)
            add(plane, props.rotation, DRM_MODE_ROTATE_0);
    }
    add(plane, props.fb, fb);
    if (!disable)
        add(plane, props.fence, uint64_t(int64_t(fence)));
    return drmModeAtomicCommit(drm.value, request.get(), flags,
                               reinterpret_cast<void *>(uintptr_t(flipCookie)));
}

void HeadsetPresenter::Impl::removeFramebuffer(Slot &slot) noexcept {
    if (!slot.fb)
        return;
    const int status = drmModeRmFB(drm.value, slot.fb);
    const int error = status ? drmFailureCode(status) : 0;
    if (!error || error == ENOENT) {
        slot.fb = 0;
        return;
    }
    muxlessLog::line("wmr-v3: remove headset framebuffer %u failed: %s (%d)\n",
                     slot.fb, std::strerror(error), error);
}

void HeadsetPresenter::Impl::clear(Slot &slot) noexcept {
    const bool preserve = keepScanout &&
        ((displayed >= 0 && &slot == &slots[displayed]) ||
         (pending.slot >= 0 && &slot == &slots[pending.slot]));
    if (slot.fb && preserve) {
        // Older libdrm headers lack CLOSEFB even on a kernel that supports it.
        // Kernels before 6.8 lack it: remove the framebuffer instead, which
        // blanks the headset until the next swapchain's first frame but
        // does not keep the buffer alive for the rest of the lease.
        struct CloseFramebuffer { uint32_t id, padding; } request{slot.fb, 0};
        if (drmIoctl(drm.value, DRM_IOWR(0xD0, CloseFramebuffer), &request))
            removeFramebuffer(slot);
    } else {
        removeFramebuffer(slot);
    }
    if (slot.gem && std::none_of(slots.begin(), slots.end(), [&](const Slot &other) {
            return &slot != &other && slot.gem == other.gem;
        }))
        drmCloseBufferHandle(drm.value, slot.gem);
    slot = {};
}

void HeadsetPresenter::Impl::stopReader() {
    {
        // Waiters must see retirement even when the reader never started.
        std::unique_lock lock(mutex);
        retiring = true;
        cancelVblanks();
        changed.notify_all();
        if (!reader.joinable())
            return;
        wait(lock, uint64_t(refreshNs) * 4, [&] {
            return lost || pending.slot < 0;
        });
        stopping = true;
    }
    while (eventfd_write(stop.value, 1) && errno == EINTR) {}
    reader.join();
}

void HeadsetPresenter::Impl::disable() noexcept {
    if (!active)
        return;
    active = false;
    try {
        // The blocking modeset orders shutdown after an outstanding page flip.
        int status;
        do {
            status = commit(0, -1, DRM_MODE_ATOMIC_ALLOW_MODESET, false, true);
        } while (status && drmFailureCode(status) == EINTR);
        check(status, "Disable headset scanout");
        muxlessLog::line("wmr-v3: headset scanout disabled connector=%u CRTC=%u\n",
                         connector, crtc);
        return;
    } catch (const std::exception &error) {
        muxlessLog::line("wmr-v3: headset shutdown connector=%u CRTC=%u: %s; removing framebuffers\n",
                         connector, crtc, error.what());
    }
    // CLOSEFB leaves a framebuffer on an active plane. RMFB also detaches it.
    for (auto &slot : slots)
        removeFramebuffer(slot);
}

HeadsetPresenter::Impl::~Impl() {
    stopReader();
    if (!keepScanout)
        disable();
    for (auto &slot : slots)
        clear(slot);
    if (pending.fence >= 0)
        close(pending.fence);
    if (modeBlob)
        drmModeDestroyPropertyBlob(drm.value, modeBlob);
}

// The deadline of a display event registered before the first commit.
constexpr uint64_t firstFlip = UINT64_MAX;

void HeadsetPresenter::Impl::flipped(uint32_t sequence, uint64_t timestamp) noexcept {
    traceWsi("flip_received", sequence, timestamp);
    const std::lock_guard lock(mutex);
    if (pending.slot < 0 || stopping)
        return;
    if (displayed >= 0)
        slots[displayed].finished = slots[displayed].point;
    if (displayed < 0) {
        for (auto &request : vblanks)
            if (request.second.deadline == firstFlip)
                request.second.deadline = timestamp;
        signalDue();
    }
    displayed = pending.slot;
    const Fd fence{std::exchange(pending.fence, -1)};
    try {
        // Match wp_presentation's vsync, hardware clock/completion and zero-copy bits.
        DesktopFeedback sample{pending.frameId, pending.submittedNs, timestamp, sequence,
                               refreshNs, 15, false, true};
        sample.sourceReadyNs = readyTime(fence.value);
        feedback.push_back(sample);
        ++generation;
        if (pending.frameId == 1)
            muxlessLog::line("wmr-v3: first headset page flip connector=%u CRTC=%u sequence=%u\n",
                             connector, crtc, sequence);
        summarize(sequence, timestamp);
        traceWsi("flip_complete", pending.frameId, sequence, timestamp, sample.sourceReadyNs);
    } catch (...) {
        fail();
    }
    pending = {};
    changed.notify_all();
}

namespace {
// This thread turns KMS events into the compositor's vblank fences, so
// background CPU load must not delay it. It does little work per event, which
// makes real-time round-robin safe; without that privilege, nice -10 or the
// strongest value RLIMIT_NICE permits (down to 20 - limit).
void prioritizeEventThread() {
    pthread_setname_np(pthread_self(), "muxless-kms");
    const sched_param realtime{1};
    if (!pthread_setschedparam(pthread_self(), SCHED_RR, &realtime)) {
        muxlessLog::line("wmr-v3: headset event thread scheduling=SCHED_RR\n");
        return;
    }
    const auto thread = id_t(syscall(SYS_gettid));
    int nice = -10;
    if (setpriority(PRIO_PROCESS, thread, nice)) {
        rlimit limit{};
        nice = !getrlimit(RLIMIT_NICE, &limit) && limit.rlim_cur > 20 && limit.rlim_cur < 30 ? 20 - int(limit.rlim_cur) : 0;
        if (nice && setpriority(PRIO_PROCESS, thread, nice))
            nice = 0;
    }
    muxlessLog::line("wmr-v3: headset event thread scheduling=nice %d\n", nice);
}
} // namespace

void HeadsetPresenter::Impl::readEvents() {
    prioritizeEventThread();
    // Only this thread reads events. Lease FD duplicates share one DRM file,
    // so no other bridge code may read from any of them.
    static thread_local Impl *owner;
    owner = this;
    drmEventContext context{};
    context.version = DRM_EVENT_CONTEXT_VERSION;
    context.page_flip_handler2 = [](int, unsigned seq, unsigned sec, unsigned usec, unsigned id, void *data) {
        if (reinterpret_cast<uintptr_t>(data) == owner->flipCookie && id == owner->crtc)
            owner->flipped(seq, uint64_t(sec) * 1'000'000'000 + uint64_t(usec) * 1000);
    };
    pollfd descriptors[]{{drm.value, POLLIN, 0}, {stop.value, POLLIN, 0}, {timer.value, POLLIN, 0}};
    for (;;) {
        const int result = poll(descriptors, 3, -1);
        if (result < 0 && errno == EINTR)
            continue;
        if (descriptors[1].revents)
            return;
        if (descriptors[2].revents & POLLIN) {
            uint64_t expirations;
            if (read(timer.value, &expirations, sizeof(expirations)) == sizeof(expirations)) {
                const std::lock_guard lock(mutex);
                signalDue();
            }
        }
        const auto events = descriptors[0].revents;
        if (result >= 0 && !(events & (POLLERR | POLLHUP | POLLNVAL))) {
            if (!(events & POLLIN))
                continue;
            errno = 0;
            if (!drmHandleEvent(drm.value, &context) || errno == EINTR || errno == EAGAIN)
                continue;
        }
        const std::lock_guard lock(mutex);
        fail();
        return;
    }
}

void HeadsetPresenter::Impl::cancelVblanks() noexcept {
    for (const auto &request : vblanks)
        request.second.event->signal();
    vblanks.clear();
}

void HeadsetPresenter::Impl::signalDue() noexcept {
    const auto now = monotonicNs();
    for (auto request = vblanks.begin(); request != vblanks.end();) {
        if (request->second.deadline > now) {
            ++request;
            continue;
        }
        traceWsi("sequence_signal", request->first, request->second.deadline, now);
        latchedNs = std::max(latchedNs, request->second.deadline);
        request->second.event->signal();
        request = vblanks.erase(request);
    }
    armTimer();
}

void HeadsetPresenter::Impl::armTimer() noexcept {
    uint64_t deadline = 0;
    for (const auto &request : vblanks)
        deadline = deadline ? std::min(deadline, request.second.deadline) : request.second.deadline;
    itimerspec when{};
    when.it_value = {time_t(deadline / 1'000'000'000), long(deadline % 1'000'000'000)};
    timerfd_settime(timer.value, TFD_TIMER_ABSTIME, &when, nullptr);
}

HeadsetPresenter::HeadsetPresenter(int leaseFd, uint32_t connectorId,
                                   const drmModeModeInfo &mode) : impl_(std::make_unique<Impl>()) {
    impl_->open(leaseFd, connectorId, mode);
}

HeadsetPresenter::~HeadsetPresenter() = default;

bool HeadsetPresenter::supportsBuffer(uint32_t fourcc, uint64_t modifier) const {
    const auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    return modifier == DRM_FORMAT_MOD_LINEAR &&
        std::any_of(s.resources.candidates.begin(), s.resources.candidates.end(), [&](const auto &candidate) {
            return (!s.plane || (candidate.plane == s.plane && candidate.crtc == s.crtc)) &&
                   std::find(candidate.formats.begin(), candidate.formats.end(), fourcc) != candidate.formats.end();
        });
}

void HeadsetPresenter::retire(bool keepScanout) {
    auto &s = *impl_;
    s.stopReader();
    // Leave the last framebuffer on the leased CRTC until the replacement takes over.
    const std::lock_guard lock(s.mutex);
    s.keepScanout = keepScanout;
    if (!keepScanout)
        s.disable();
}

uint32_t HeadsetPresenter::addBuffer(int dmaBufFd, uint32_t width, uint32_t height, uint32_t fourcc,
                                    uint32_t pitch, uint32_t offset, uint64_t modifier) {
    auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    if (width != s.mode.hdisplay || height != s.mode.vdisplay)
        throw std::runtime_error("Headset framebuffer extent " + std::to_string(width) + "x" +
                                 std::to_string(height) + " does not match the leased mode " +
                                 std::to_string(s.mode.hdisplay) + "x" + std::to_string(s.mode.vdisplay));
    if (modifier != DRM_FORMAT_MOD_LINEAR || !pitch || (s.count && fourcc != s.format))
        throw std::runtime_error("Headset framebuffer does not match the linear scanout format");
    if (s.count >= s.slots.size() || s.active || s.retiring)
        throw std::logic_error("Cannot add more framebuffers to the headset presenter");
    auto &slot = s.slots[s.count];
    try {
        check(drmPrimeFDToHandle(s.drm.value, dmaBufFd, &slot.gem), "Import headset DMA-BUF");
        const uint32_t handles[4]{slot.gem}, pitches[4]{pitch}, offsets[4]{offset};
        const uint64_t modifiers[4]{modifier};
        const auto result = s.resources.modifiers
            ? drmModeAddFB2WithModifiers(s.drm.value, width, height, fourcc, handles, pitches,
                                         offsets, modifiers, &slot.fb, DRM_MODE_FB_MODIFIERS)
            : drmModeAddFB2(s.drm.value, width, height, fourcc, handles, pitches, offsets, &slot.fb, 0);
        check(result, "Create headset framebuffer");
        if (s.count == 0) {
            s.select(slot.fb, fourcc);
            s.format = fourcc;
            muxlessLog::line("wmr-v3: preflight headset KMS TEST_ONLY passed connector=%u CRTC=%u "
                             "plane=%u mode=%ux%u@%.6fHz fourcc=0x%08x modifier=0x%llx pitch=%u offset=%u\n",
                             s.connector, s.crtc, s.plane, width, height, refresh(s.mode), fourcc,
                             static_cast<unsigned long long>(modifier), pitch, offset);
        }
    } catch (...) {
        muxlessLog::line("wmr-v3: preflight headset buffer setup failed connector=%u CRTC=%u plane=%u "
                         "slot=%u extent=%ux%u fourcc=0x%08x modifier=0x%llx pitch=%u offset=%u\n",
                         s.connector, s.crtc, s.plane, s.count, width, height, fourcc,
                         static_cast<unsigned long long>(modifier), pitch, offset);
        s.clear(slot);
        throw;
    }
    return s.count++;
}

void HeadsetPresenter::presentSyncFile(uint32_t index, uint64_t point, uint64_t frameId, int syncFileFd) {
    auto &s = *impl_;
    traceWsi("flip_begin", frameId, index, point);
    std::unique_lock lock(s.mutex);
    // KMS waits on the in-fence without a limit, so a pending flip only means
    // the GPU has not finished the previous copy. Shader compilation, loading
    // and recovery stalls are survivable; only a stall this long is a fault.
    constexpr uint64_t flipStallLimitNs = 2'000'000'000;
    s.wait(lock, flipStallLimitNs, [&] { return s.lost || s.retiring || s.pending.slot < 0; });
    if (s.retiring)
        throw std::runtime_error("The headset swapchain was replaced");
    if (s.pending.slot >= 0) {
        s.fail();
        throw std::runtime_error("The previous headset flip did not complete within 2 s");
    }
    if (s.lost)
        throw std::runtime_error("The headset lease was lost");
    if (index >= s.count || point <= s.slots[index].point || s.displayed == int(index) || syncFileFd < -1)
        throw std::logic_error("Invalid headset frame point or sync-file descriptor");
    auto &slot = s.slots[index];
    try {
        const auto flags = DRM_MODE_PAGE_FLIP_EVENT |
                           (s.active ? DRM_MODE_ATOMIC_NONBLOCK : DRM_MODE_ATOMIC_ALLOW_MODESET);
        const auto submitted = monotonicNs();
        check(s.commit(slot.fb, syncFileFd, flags, !s.active), "Commit headset framebuffer");
        traceWsi("flip_commit", frameId, index, point, submitted);
        const int traceFence = s.traceReady && syncFileFd >= 0 ? fcntl(syncFileFd, F_DUPFD_CLOEXEC, 0) : -1;
        s.pending = {int(index), frameId, submitted, traceFence};
        s.active = true;
        slot.point = point;
    } catch (...) {
        s.fail();
        throw;
    }
}

int HeadsetPresenter::releasable(const uint32_t *indices, const uint64_t *points, uint32_t count,
                                uint64_t timeoutNs) {
    auto &s = *impl_;
    std::unique_lock lock(s.mutex);
    int available = -1;
    const auto find = [&] {
        if (s.lost || s.retiring)
            return true;
        for (uint32_t i = 0; i < count; ++i) {
            if (indices[i] < s.count && s.slots[indices[i]].finished >= points[i]) {
                available = int(i);
                return true;
            }
        }
        return false;
    };
    if (count && !find())
        s.wait(lock, timeoutNs, find);
    return available;
}

void HeadsetPresenter::dispatch(bool wait, uint64_t timeoutNs) {
    if (!wait)
        return;
    auto &s = *impl_;
    std::unique_lock lock(s.mutex);
    s.wait(lock, timeoutNs, [&] { return s.lost || s.retiring || !s.feedback.empty(); });
}

uint64_t HeadsetPresenter::feedbackGeneration() const {
    const auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    return s.generation;
}

void HeadsetPresenter::waitForFeedback(uint64_t generation, uint64_t timeoutNs) {
    auto &s = *impl_;
    std::unique_lock lock(s.mutex);
    s.wait(lock, timeoutNs, [&] { return s.lost || s.retiring || s.generation != generation; });
}

void HeadsetPresenter::wakeFeedbackWaiters() {
    auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    ++s.generation;
    s.changed.notify_all();
}

std::vector<DesktopFeedback> HeadsetPresenter::takeFeedback() {
    auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    std::vector<DesktopFeedback> result;
    result.swap(s.feedback);
    return result;
}

bool HeadsetPresenter::closeRequested() const {
    const auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    return s.lost || s.retiring;
}

VkResult HeadsetPresenter::queueVblank(std::shared_ptr<DisplayEvent> event) {
    auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    if (s.lost || s.retiring)
        return VK_ERROR_OUT_OF_DATE_KHR;
    if (!event)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    // Before this presenter's first commit the connector may still be lit by
    // the swapchain it replaces: anchor on that CRTC. Only a dark connector
    // makes the event wait for the first flip.
    uint32_t crtc = s.crtc;
    if (!s.active) {
        const std::unique_ptr<drmModeConnector, decltype(&drmModeFreeConnector)> output(
            drmModeGetConnectorCurrent(s.drm.value, s.connector), drmModeFreeConnector);
        const std::unique_ptr<drmModeEncoder, decltype(&drmModeFreeEncoder)> encoder(
            output && output->encoder_id ? drmModeGetEncoder(s.drm.value, output->encoder_id) : nullptr,
            drmModeFreeEncoder);
        uint64_t sequence{}, timestamp{};
        crtc = encoder ? encoder->crtc_id : 0;
        if (crtc && (drmCrtcGetSequence(s.drm.value, crtc, &sequence, &timestamp) || !timestamp))
            crtc = 0;
    }
    if (!crtc) {
        try {
            s.vblanks.emplace(eventCookie(), Impl::VblankRequest{std::move(event), firstFlip});
        } catch (const std::bad_alloc &) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return VK_SUCCESS;
    }
    // Anchor on the CRTC's latest vblank timestamp at every request, so the
    // shifted schedule never drifts from the hardware.
    uint64_t sequence{}, timestamp{};
    if (const int status = drmCrtcGetSequence(s.drm.value, crtc, &sequence, &timestamp)) {
        const int error = drmFailureCode(status);
        muxlessLog::line("wmr-v3: headset vblank query failed on CRTC %u (errno %d)\n", crtc, error);
        if (error == ENODEV || error == ENOENT || error == EIO)
            s.fail();
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    const uint64_t first = timestamp + s.refreshNs - s.leadNs();
    const auto now = monotonicNs();
    uint64_t deadline = now < first ? first : first + ((now - first) / s.refreshNs + 1) * s.refreshNs;
    // Each refresh signals once. A lead that shrank after this refresh's
    // shifted vblank fired would otherwise schedule it again; the lead never
    // exceeds half a refresh, so that is any deadline this close to the last.
    if (deadline < s.latchedNs + s.refreshNs / 2)
        deadline += s.refreshNs;
    try {
        const auto cookie = eventCookie();
        s.vblanks.emplace(cookie, Impl::VblankRequest{std::move(event), deadline});
        traceWsi("sequence_armed", cookie, deadline, now, s.leadNs());
    } catch (const std::bad_alloc &) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    s.armTimer();
    return VK_SUCCESS;
}

VkResult HeadsetPresenter::counter(uint64_t *value) const {
    const auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    if (s.lost || s.retiring)
        return VK_ERROR_OUT_OF_DATE_KHR;
    if (s.displayed < 0) {
        *value = 0;
        return VK_SUCCESS;
    }
    uint64_t sequence{}, timestamp{};
    if (drmCrtcGetSequence(s.drm.value, s.crtc, &sequence, &timestamp))
        return VK_ERROR_SURFACE_LOST_KHR;
    if (s.latchedNs > timestamp || monotonicNs() >= timestamp + s.refreshNs - s.leadNs())
        ++sequence;  // The shifted vblank of the next refresh has already passed.
    sequence = s.lastSequence = std::max(sequence, s.lastSequence);
    if (!s.haveBase) {
        s.baseSequence = sequence;
        s.haveBase = true;
    }
    if (sequence < s.baseSequence)
        return VK_ERROR_SURFACE_LOST_KHR;
    *value = sequence - s.baseSequence;
    traceWsi("counter", *value, sequence, timestamp, s.baseSequence);
    return VK_SUCCESS;
}

void HeadsetPresenter::copyTime(uint64_t ns) {
    auto &s = *impl_;
    const std::lock_guard lock(s.mutex);
    // Follow a slower copy at once and relax by 1/128 per frame (about one
    // second at 90 Hz), so a single spike does not hold the latch early.
    s.copyPeakNs = std::max(ns, s.copyPeakNs - (s.copyPeakNs >> 7));
}

} // namespace v3
