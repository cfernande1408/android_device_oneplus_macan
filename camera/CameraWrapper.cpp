/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Camera HAL3 wrapper that lengthens the exposure in low light.
 *
 * The Oplus AE keeps the exposure at 1/30 s or shorter and raises the
 * gain instead, so photos taken by third-party apps get very noisy in
 * the dark. The HAL honours ANDROID_CONTROL_AE_PRIORITY_MODE, so in low
 * light this wrapper asks for exposure time priority with a longer
 * exposure, 1/10 s at most by default, and lets the AE pick the gain.
 * Requests from apps that set their own exposure, use flash, record
 * video or use a vendor operation mode pass through untouched.
 *
 * The scene light is read from the CamX AEC vendor tags of each result,
 * as the standard sensor keys in the Oplus results only hold
 * placeholders. Results are watched through the callback table the
 * Oplus OemLayer gives CamX.
 *
 * The Qualcomm/Oplus HAL uses its own, longer versions of
 * camera_module_t, camera3_device_ops_t and the request structs, so
 * the wrapper copies them as opaque blocks, finds the device entry
 * points by symbol name, edits requests in place and hooks only the
 * first callback, which every version keeps at the same offset.
 */

#define LOG_TAG "CameraWrapper"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <hardware/camera3.h>
#include <log/log.h>
#include <system/camera_metadata.h>

#ifndef WRAPPED_MODULE_PATH
#define WRAPPED_MODULE_PATH "/odm/lib64/hw/camera.oemlayer.v2.so"
#endif

#define PROP_PREFIX "persist.vendor.camera.expprio."

// Gralloc usage bit set on streams that feed a video encoder.
#define USAGE_VIDEO_ENCODER 0x00010000U

namespace {

// Kept free of the C++ library so that the module only needs libc,
// libdl, liblog, libcutils and libcamera_metadata.

class Lock {
  public:
    explicit Lock(pthread_mutex_t* m) : mMutex(m) { pthread_mutex_lock(mMutex); }
    ~Lock() { pthread_mutex_unlock(mMutex); }

  private:
    pthread_mutex_t* mMutex;
};

template <typename T>
T clampValue(T v, T lo, T hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

struct Tuning {
    bool enabled;
    // Longest exposure the wrapper asks for, in us.
    int64_t maxExposureUs;
    // ISO the wrapper aims for once it has taken over.
    int32_t isoTarget;
    // Take over when the scene needs more than this ISO at 1/60 s.
    int32_t engageIso;
};

typedef void (*ProcessCaptureResultFn)(const camera3_callback_ops_t*,
                                       const camera3_capture_result_t*);
typedef int (*InitializeFn)(const camera3_device_t*, const camera3_callback_ops_t*);
typedef int (*ConfigureStreamsFn)(const camera3_device_t*, camera3_stream_configuration_t*);
typedef int (*ProcessCaptureRequestFn)(const camera3_device_t*, camera3_capture_request_t*);

// Room for the vendor's device ops table; it only calls what it knows.
constexpr int kOpsSlots = 32;

struct Session {
    camera3_device_t* device;
    const void* realOps;
    void* ops[kOpsSlots];
    InitializeFn realInitialize;
    ConfigureStreamsFn realConfigureStreams;
    ProcessCaptureRequestFn realProcessCaptureRequest;
    int (*realClose)(hw_device_t*);

    camera3_callback_ops_t* callbacks;
    ProcessCaptureResultFn realProcessCaptureResult;

    Tuning tuning;

    // Updated from the request thread only.
    camera_metadata_t* lastSettings;
    bool eligibleStreams;
    bool active;
    int64_t activeExposureNs;

    // Updated from the result threads.
    pthread_mutex_t resultLock;
    // Exposure time * sensitivity of the latest results, smoothed,
    // in us * ISO. The AE keeps the image brightness constant, so this
    // follows the scene light whether or not the wrapper is active.
    double lightProduct;
    uint32_t resultCount;
    // The HAL may report exposure and sensitivity in different partial
    // results, so each is kept until the other one for the frame arrives.
    uint32_t exposureFrame, sensitivityFrame;
    int64_t exposureNs;
    int32_t sensitivity;
    uint32_t seenResults, seenExposure, seenSensitivity;
    // Consecutive frames on each side of the thresholds, so that the AE
    // settling at start-up or a short flash of light changes nothing.
    uint32_t framesAboveEngage, framesBelowRelease;
};

// One session per open camera; a few cameras can be open at once.
constexpr int kMaxSessions = 16;
pthread_mutex_t gSessionsLock = PTHREAD_MUTEX_INITIALIZER;
Session* gSessions[kMaxSessions];

camera_module_t* gRealModule;

// Oplus OemLayer helpers, when the wrapped module has them: the OemLayer
// gives CamX a callback table of its own, and every result from CamX
// passes through it, so that is where the results are watched.
typedef void* (*GetOemCamDevFn)(const camera3_device_t*);
typedef camera3_callback_ops_t* (*GetOemCbOpsFn)(void*);
GetOemCamDevFn gGetOemCamDev;
GetOemCbOpsFn gGetOemCbOps;

// The CamX AEC reports its real exposure and gain in these vendor tags;
// on Oplus the standard sensor keys of a result only echo placeholders.
uint32_t gTagAecExposure, gTagAecGain;
bool gTagsResolved;

void resolveVendorTags() {
    if (gTagsResolved) return;
    gTagsResolved = true;
    for (uint32_t section = 0x8000; section < 0x8800; section++) {
        const char* name = get_camera_metadata_section_name(section << 16);
        if (name == nullptr || strcmp(name, "org.quic.camera2.statsconfigs") != 0) continue;
        for (uint32_t i = 0; i < 0x100; i++) {
            uint32_t tag = (section << 16) | i;
            const char* t = get_camera_metadata_tag_name(tag);
            if (t == nullptr) continue;
            if (strcmp(t, "AECExposureTime") == 0) gTagAecExposure = tag;
            if (strcmp(t, "AECLinearGain") == 0) gTagAecGain = tag;
        }
        break;
    }
    ALOGI("AEC vendor tags: exposure 0x%08x, gain 0x%08x", gTagAecExposure, gTagAecGain);
}

Session* getSession(const camera3_device_t* device) {
    Lock lock(&gSessionsLock);
    for (Session* s : gSessions) {
        if (s != nullptr && s->device == device) return s;
    }
    return nullptr;
}

bool addSession(Session* session) {
    Lock lock(&gSessionsLock);
    for (Session*& s : gSessions) {
        if (s == nullptr) {
            s = session;
            return true;
        }
    }
    return false;
}

Session* getSessionByCallbacks(const camera3_callback_ops_t* callbacks) {
    Lock lock(&gSessionsLock);
    for (Session* s : gSessions) {
        if (s != nullptr && s->callbacks == callbacks) return s;
    }
    return nullptr;
}

Session* removeSession(const camera3_device_t* device) {
    Lock lock(&gSessionsLock);
    for (Session*& s : gSessions) {
        if (s != nullptr && s->device == device) {
            Session* found = s;
            s = nullptr;
            return found;
        }
    }
    return nullptr;
}

Tuning readTuning() {
    Tuning t;
    t.enabled = property_get_bool(PROP_PREFIX "enable", true);
    t.maxExposureUs = property_get_int64(PROP_PREFIX "max_exposure_us", 100000);
    t.isoTarget = property_get_int32(PROP_PREFIX "iso_target", 800);
    t.engageIso = property_get_int32(PROP_PREFIX "engage_iso", 1600);
    if (t.maxExposureUs < 16667 || t.isoTarget <= 0 || t.engageIso <= 0) {
        ALOGE("Invalid tuning, disabling");
        t.enabled = false;
    }
    return t;
}

bool findU8(const camera_metadata_t* m, uint32_t tag, uint8_t* out) {
    camera_metadata_ro_entry_t e;
    if (find_camera_metadata_ro_entry(m, tag, &e) != 0 || e.count < 1) return false;
    *out = e.data.u8[0];
    return true;
}

/*
 * Returns the exposure to request in ns, or 0 to leave the request
 * as the app sent it.
 */
constexpr uint32_t kSettleFrames = 30;
constexpr uint32_t kStableFrames = 15;

int64_t decideExposure(Session* s, const camera_metadata_t* settings) {
    if (!s->tuning.enabled || !s->eligibleStreams || settings == nullptr || !s->callbacks)
        return 0;

    uint8_t v;
    if (findU8(settings, ANDROID_CONTROL_MODE, &v) &&
        v != ANDROID_CONTROL_MODE_AUTO && v != ANDROID_CONTROL_MODE_USE_SCENE_MODE)
        return 0;
    if (!findU8(settings, ANDROID_CONTROL_AE_MODE, &v) || v != ANDROID_CONTROL_AE_MODE_ON)
        return 0;
    if (findU8(settings, ANDROID_CONTROL_AE_PRIORITY_MODE, &v) &&
        v != ANDROID_CONTROL_AE_PRIORITY_MODE_OFF)
        return 0;  // the app asked for its own priority
    if (findU8(settings, ANDROID_CONTROL_CAPTURE_INTENT, &v) &&
        v != ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW &&
        v != ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE &&
        v != ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG)
        return 0;

    // Keep whatever was in place while the AE is locked.
    if (findU8(settings, ANDROID_CONTROL_AE_LOCK, &v) && v == ANDROID_CONTROL_AE_LOCK_ON)
        return s->active ? s->activeExposureNs : 0;

    // Never go past the frame duration the app allows.
    int64_t maxUs = s->tuning.maxExposureUs;
    camera_metadata_ro_entry_t e;
    if (find_camera_metadata_ro_entry(settings, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, &e) == 0 &&
        e.count == 2 && e.data.i32[0] > 0)
        maxUs = clampValue<int64_t>(1000000 / e.data.i32[0], 0, maxUs);

    double light;
    uint32_t count, above, below;
    {
        Lock lock(&s->resultLock);
        light = s->lightProduct;
        count = s->resultCount;
        above = s->framesAboveEngage;
        below = s->framesBelowRelease;
    }
    // Let the AE settle after the streams are configured.
    if (count < kSettleFrames) return s->active ? s->activeExposureNs : 0;

    if (!s->active && above < kStableFrames) return 0;
    if (s->active && below >= kStableFrames) return 0;

    int64_t wantUs = static_cast<int64_t>(light / s->tuning.isoTarget);
    wantUs = clampValue<int64_t>(wantUs, 20000, maxUs);
    if (wantUs <= 20000 && !s->active) return 0;

    int64_t wantNs = wantUs * 1000;
    // Avoid nudging the exposure for small changes in the light, but
    // always settle on the limit.
    if (s->active && wantUs < maxUs && llabs(wantNs - s->activeExposureNs) * 10 < s->activeExposureNs)
        return s->activeExposureNs;
    return wantNs;
}

int setEntry(camera_metadata_t* m, uint32_t tag, const void* data) {
    camera_metadata_entry_t e;
    if (find_camera_metadata_entry(m, tag, &e) == 0)
        return update_camera_metadata_entry(m, e.index, data, 1, nullptr);
    return add_camera_metadata_entry(m, tag, data, 1);
}

camera_metadata_t* buildSettings(const camera_metadata_t* base, int64_t exposureNs) {
    camera_metadata_t* m = allocate_camera_metadata(get_camera_metadata_entry_count(base) + 4,
                                                    get_camera_metadata_data_count(base) + 32);
    if (m == nullptr) return nullptr;
    if (append_camera_metadata(m, base) != 0) {
        free_camera_metadata(m);
        return nullptr;
    }
    uint8_t mode = exposureNs ? ANDROID_CONTROL_AE_PRIORITY_MODE_SENSOR_EXPOSURE_TIME_PRIORITY
                              : ANDROID_CONTROL_AE_PRIORITY_MODE_OFF;
    int ret = setEntry(m, ANDROID_CONTROL_AE_PRIORITY_MODE, &mode);
    if (ret == 0 && exposureNs) ret = setEntry(m, ANDROID_SENSOR_EXPOSURE_TIME, &exposureNs);
    if (ret != 0) {
        free_camera_metadata(m);
        return nullptr;
    }
    return m;
}

/* Callbacks from the HAL to the framework */

// Called with resultLock held, once per frame with its exposure and gain.
void updateLight(Session* s) {
    double product = s->exposureNs / 1000.0 * s->sensitivity;
    s->lightProduct = s->resultCount ? s->lightProduct * 0.8 + product * 0.2 : product;
    s->resultCount++;
    const double engage = 16667.0 * s->tuning.engageIso;
    s->framesAboveEngage = s->lightProduct >= engage ? s->framesAboveEngage + 1 : 0;
    s->framesBelowRelease = s->lightProduct < engage * 0.7 ? s->framesBelowRelease + 1 : 0;
    if ((s->resultCount % 60) == 0)
        ALOGV("active=%d exposure=%" PRId64 "us iso=%d light=%.0f", s->active,
              s->exposureNs / 1000, s->sensitivity, s->lightProduct);
}

void cbProcessCaptureResult(const camera3_callback_ops_t* ops,
                            const camera3_capture_result_t* result) {
    Session* s = getSessionByCallbacks(ops);
    if (s == nullptr) {
        ALOGE("result for unknown callbacks %p", ops);
        return;
    }
    camera_metadata_ro_entry_t aecExp, aecGain;
    if (result->result != nullptr && gTagAecExposure && gTagAecGain &&
        find_camera_metadata_ro_entry(result->result, gTagAecExposure, &aecExp) == 0 &&
        find_camera_metadata_ro_entry(result->result, gTagAecGain, &aecGain) == 0 &&
        aecExp.type == TYPE_INT64 && aecGain.type == TYPE_FLOAT && aecExp.count >= 1 &&
        aecGain.count >= 1 && aecExp.data.i64[0] > 0 && aecGain.data.f[0] > 0) {
        Lock lock(&s->resultLock);
        s->seenResults++;
        s->seenExposure++;
        s->seenSensitivity++;
        s->exposureNs = aecExp.data.i64[0];
        // Linear gain 1 is the base ISO of 100.
        s->sensitivity = static_cast<int32_t>(aecGain.data.f[0] * 100);
        updateLight(s);
    } else if (result->result != nullptr) {
        camera_metadata_ro_entry_t e;
        Lock lock(&s->resultLock);
        s->seenResults++;
        bool update = false;
        if (find_camera_metadata_ro_entry(result->result, ANDROID_SENSOR_EXPOSURE_TIME, &e) == 0 &&
            e.count == 1 && e.data.i64[0] > 0) {
            s->exposureNs = e.data.i64[0];
            s->exposureFrame = result->frame_number;
            s->seenExposure++;
            update = true;
        }
        if (find_camera_metadata_ro_entry(result->result, ANDROID_SENSOR_SENSITIVITY, &e) == 0 &&
            e.count == 1 && e.data.i32[0] > 0) {
            s->sensitivity = e.data.i32[0];
            s->sensitivityFrame = result->frame_number;
            s->seenSensitivity++;
            update = true;
        }
        if (update && s->seenExposure && s->seenSensitivity &&
            s->exposureFrame == s->sensitivityFrame)
            updateLight(s);
    }
    s->realProcessCaptureResult(ops, result);
}

// Returns whether [p, p + len) lies in one writable mapping.
bool isWritable(const void* p, size_t len) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uintptr_t addr = reinterpret_cast<uintptr_t>(p);
#if defined(__aarch64__)
    // Heap pointers carry a tag in the top byte; the maps file doesn't.
    addr &= (1ULL << 56) - 1;
#endif
    bool writable = false;
    char buf[4096];
    size_t have = 0;
    for (;;) {
        ssize_t n = read(fd, buf + have, sizeof(buf) - 1 - have);
        if (n <= 0) break;
        have += n;
        buf[have] = 0;
        char* line = buf;
        char* nl;
        while ((nl = strchr(line, '\n')) != nullptr) {
            *nl = 0;
            char* end;
            unsigned long lo = strtoul(line, &end, 16);
            unsigned long hi = (*end == '-') ? strtoul(end + 1, &end, 16) : 0;
            if (addr >= lo && addr + len <= hi) {
                writable = end[0] == ' ' && end[2] == 'w';
                close(fd);
                return writable;
            }
            line = nl + 1;
        }
        have = strlen(line);
        if (have >= sizeof(buf) - 1) have = 0;  // overlong line, drop it
        memmove(buf, line, have);
    }
    close(fd);
    return writable;
}

/* Device operations from the framework to the HAL */

bool hookCallbacks(Session* s, camera3_callback_ops_t* cb, const char* where) {
    if (cb == nullptr || cb->process_capture_result == nullptr ||
        !isWritable(&cb->process_capture_result, sizeof(void*)))
        return false;
    Lock lock(&gSessionsLock);
    s->callbacks = cb;
    s->realProcessCaptureResult = cb->process_capture_result;
    cb->process_capture_result = cbProcessCaptureResult;
    ALOGI("hooked results at %s", where);
    return true;
}

int devInitialize(const camera3_device_t* device, const camera3_callback_ops_t* callbacks) {
    Session* s = getSession(device);
    if (s == nullptr) return -ENODEV;

    if (gGetOemCamDev != nullptr && gGetOemCbOps != nullptr) {
        int ret = s->realInitialize(device, callbacks);
        void* oemDev = ret == 0 ? gGetOemCamDev(device) : nullptr;
        if (oemDev == nullptr || !hookCallbacks(s, gGetOemCbOps(oemDev), "the OemLayer"))
            ALOGE("can't hook results, staying out of the way");
        return ret;
    }

    // Hook the framework's callback in place: its struct may be longer
    // than ours, and the HAL hands this same pointer back.
    if (!hookCallbacks(s, const_cast<camera3_callback_ops_t*>(callbacks), "the framework"))
        ALOGE("can't hook results, staying out of the way");
    return s->realInitialize(device, callbacks);
}

int devConfigureStreams(const camera3_device_t* device, camera3_stream_configuration_t* list) {
    Session* s = getSession(device);
    if (s == nullptr) return -ENODEV;

    s->tuning = readTuning();
    resolveVendorTags();
    bool eligible = list->operation_mode == CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE;
    for (uint32_t i = 0; eligible && i < list->num_streams; i++) {
        if (list->streams[i]->usage & USAGE_VIDEO_ENCODER) eligible = false;
    }
    s->eligibleStreams = eligible;
    s->active = false;
    s->activeExposureNs = 0;
    {
        Lock lock(&s->resultLock);
        s->lightProduct = 0;
        s->resultCount = 0;
        s->seenResults = s->seenExposure = s->seenSensitivity = 0;
        s->framesAboveEngage = s->framesBelowRelease = 0;
    }
    ALOGI("configure: mode=0x%x streams=%u eligible=%d enabled=%d", list->operation_mode,
          list->num_streams, eligible, s->tuning.enabled);
    return s->realConfigureStreams(device, list);
}

int devProcessCaptureRequest(const camera3_device_t* device, camera3_capture_request_t* request) {
    Session* s = getSession(device);
    if (s == nullptr) return -ENODEV;

    if (request->settings != nullptr) {
        camera_metadata_t* copy = clone_camera_metadata(request->settings);
        if (copy != nullptr) {
            if (s->lastSettings) free_camera_metadata(s->lastSettings);
            s->lastSettings = copy;
        }
    }

    int64_t exposureNs = decideExposure(s, s->lastSettings);
    // The HAL reuses the last settings it got when settings is null, so
    // the original settings go back explicitly when the wrapper lets go.
    bool rewrite = exposureNs != 0 || s->active;
    if (!rewrite || s->lastSettings == nullptr)
        return s->realProcessCaptureRequest(device, request);

    camera_metadata_t* settings = buildSettings(s->lastSettings, exposureNs);
    if (settings == nullptr) return s->realProcessCaptureRequest(device, request);

    if (!s->active && exposureNs) ALOGI("taking over, exposure %" PRId64 "us", exposureNs / 1000);
    if (s->active && !exposureNs) ALOGI("letting go");
    s->active = exposureNs != 0;
    s->activeExposureNs = exposureNs;

    // Swap the settings in place: the vendor's request struct is longer
    // than camera3_capture_request_t.
    const camera_metadata_t* appSettings = request->settings;
    request->settings = settings;
    int ret = s->realProcessCaptureRequest(device, request);
    request->settings = appSettings;
    free_camera_metadata(settings);
    return ret;
}

int devClose(hw_device_t* dev) {
    camera3_device_t* device = reinterpret_cast<camera3_device_t*>(dev);
    Session* s = getSession(device);
    if (s == nullptr) return -ENODEV;
    // Give the framework its callback back first, so results delivered
    // while the HAL shuts down still reach it.
    if (s->callbacks != nullptr) s->callbacks->process_capture_result = s->realProcessCaptureResult;
    removeSession(device);
    // Restore the HAL's own pointers before it tears the device down.
    device->ops = static_cast<camera3_device_ops_t*>(const_cast<void*>(s->realOps));
    device->common.close = s->realClose;
    int ret = s->realClose(dev);
    if (s->lastSettings) free_camera_metadata(s->lastSettings);
    pthread_mutex_destroy(&s->resultLock);
    free(s);
    return ret;
}

/* Module */

// Finds the slot of the vendor's ops table that points to a function
// whose symbol name contains the given text.
int findSlot(void* const* table, const char* name) {
    for (int i = 0; i < 16; i++) {
        Dl_info info;
        if (table[i] != nullptr && dladdr(table[i], &info) && info.dli_sname != nullptr &&
            strstr(info.dli_sname, name) != nullptr)
            return i;
    }
    return -1;
}

int moduleOpen(const hw_module_t* /* module */, const char* id, hw_device_t** device) {
    if (gRealModule == nullptr) return -ENODEV;
    int ret = gRealModule->common.methods->open(&gRealModule->common, id, device);
    if (ret != 0 || *device == nullptr) return ret;

    camera3_device_t* dev = reinterpret_cast<camera3_device_t*>(*device);
    if (dev->common.version < CAMERA_DEVICE_API_VERSION_3_2 || dev->ops == nullptr) return 0;

    void* const* realOps = reinterpret_cast<void* const*>(dev->ops);
    int initSlot = findSlot(realOps, "initialize");
    int configureSlot = findSlot(realOps, "configure_streams");
    int requestSlot = findSlot(realOps, "process_capture_request");
    if (initSlot < 0 || configureSlot < 0 || requestSlot < 0) {
        ALOGE("camera %s: unknown ops layout (%d/%d/%d), not wrapping", id, initSlot,
              configureSlot, requestSlot);
        return 0;
    }

    Session* s = static_cast<Session*>(calloc(1, sizeof(Session)));
    if (s == nullptr) return 0;  // leave the camera unwrapped
    pthread_mutex_init(&s->resultLock, nullptr);
    s->device = dev;
    s->realOps = realOps;
    memcpy(s->ops, realOps, sizeof(s->ops));
    s->realInitialize = reinterpret_cast<InitializeFn>(realOps[initSlot]);
    s->realConfigureStreams = reinterpret_cast<ConfigureStreamsFn>(realOps[configureSlot]);
    s->realProcessCaptureRequest = reinterpret_cast<ProcessCaptureRequestFn>(realOps[requestSlot]);
    s->ops[initSlot] = reinterpret_cast<void*>(devInitialize);
    s->ops[configureSlot] = reinterpret_cast<void*>(devConfigureStreams);
    s->ops[requestSlot] = reinterpret_cast<void*>(devProcessCaptureRequest);
    s->realClose = dev->common.close;
    if (!addSession(s)) {
        pthread_mutex_destroy(&s->resultLock);
        free(s);
        return 0;
    }
    dev->ops = reinterpret_cast<camera3_device_ops_t*>(s->ops);
    dev->common.close = devClose;
    ALOGI("wrapped camera %s (ops slots %d/%d/%d)", id, initSlot, configureSlot, requestSlot);
    return 0;
}

hw_module_methods_t gModuleMethods = {
        .open = moduleOpen,
};

int stubGetNumberOfCameras() {
    return 0;
}

// The vendor's camera_module_t is longer than AOSP's; keep room for it.
constexpr size_t kModuleSize = 1024;

union ModuleStorage {
    camera_module_t module;
    unsigned char raw[kModuleSize];
};

// Size of the object at p, as the dynamic linker knows it.
size_t symbolSize(const void* p) {
    const char* base = static_cast<const char*>(p);
    size_t size = 0;
    Dl_info info;
    while (size < kModuleSize && dladdr(base + size, &info) && info.dli_saddr == p) size += 8;
    return size;
}

}  // namespace

// Filled in from the wrapped module when this library is loaded. The
// constructor writes to the hidden name so that the write can't land on
// another module's HAL_MODULE_INFO_SYM through symbol interposition.
extern "C" {
__attribute__((visibility("hidden"))) ModuleStorage camera_wrapper_module = {
        .module =
                {
                        .common =
                                {
                                        .tag = HARDWARE_MODULE_TAG,
                                        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
                                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                                        .id = CAMERA_HARDWARE_MODULE_ID,
                                        .name = "Camera wrapper",
                                        .author = "The LineageOS Project",
                                        .methods = &gModuleMethods,
                                },
                        .get_number_of_cameras = stubGetNumberOfCameras,
                },
};
__attribute__((visibility("default"), alias("camera_wrapper_module"))) extern ModuleStorage
        HAL_MODULE_INFO_SYM;
}

__attribute__((constructor)) static void loadWrappedModule() {
    void* handle = dlopen(WRAPPED_MODULE_PATH, RTLD_NOW);
    if (handle == nullptr) {
        ALOGE("dlopen %s: %s", WRAPPED_MODULE_PATH, dlerror());
        return;
    }
    auto* real = static_cast<camera_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));
    if (real == nullptr) {
        ALOGE("no %s in %s", HAL_MODULE_INFO_SYM_AS_STR, WRAPPED_MODULE_PATH);
        return;
    }
    size_t size = symbolSize(real);
    if (size < sizeof(camera_module_t)) {
        ALOGE("%s is %zu bytes, smaller than camera_module_t", HAL_MODULE_INFO_SYM_AS_STR, size);
        return;
    }
    gRealModule = real;
    gGetOemCamDev = reinterpret_cast<GetOemCamDevFn>(
            dlsym(handle, "_ZN11OCamera3Dev17GetOemCamDevByOemEPK14camera3_device"));
    gGetOemCbOps = reinterpret_cast<GetOemCbOpsFn>(dlsym(handle, "_ZN11OCamera3Dev11GetOemCbOpsEv"));
    // Expose everything the wrapped module offers; only open() is ours.
    memcpy(camera_wrapper_module.raw, real, size);
    camera_wrapper_module.module.common.methods = &gModuleMethods;
    camera_wrapper_module.module.common.dso = nullptr;
    ALOGI("wrapping %s (module API 0x%x, %zu bytes, OemLayer hooks %s)", WRAPPED_MODULE_PATH,
          real->common.module_api_version, size,
          gGetOemCamDev && gGetOemCbOps ? "found" : "not found");
}
