/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * DF_1_GLOBAL lets QCodec2 plugins loaded later bind to these wrappers.
 * On msmnile and sdm845 with matching blob build IDs, decideOpbFormats()
 * selects UBWC for 8-bit MPEG-2 so linear thumbnail buffers do not fail QBUF.
 * During non-secure MPEG-2 output, handleCodecOutputsDone() sets a thread-local
 * flag so canColorConvertTo() can advertise UBWC-to-NV12 readback.
 * Qualcomm performs the conversion. Other codecs keep their original behavior.
 */

#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/system_properties.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#define SELECT_OPB "_ZN3qc214QC2V4l2Decoder16decideOpbFormatsENS_4v4l28BitDepthE"
#define OUTPUTS_DONE "_ZN3qc212QC2Component22handleCodecOutputsDoneENSt3__110shared_ptrINS_8QC2Codec21OutputBuffersDoneInfoEEE"
#define CONVERSIONS "_ZNK3qc217QC2ImageConverter12Capabilities17canColorConvertToEj"
#define EXPORT(sym) __attribute__((visibility("default"))) __asm__(sym)
#define LOG_TAG "QC2CodecShim"

namespace {
static_assert(sizeof(void*) == 4);
constexpr uint32_t kLinear = 0x7fa30c04;
constexpr uint32_t kUbwc = 0x7fa30c06;
thread_local bool mpegOutput;

// ARM32 libc++ vector<uint32_t> returned by const reference.
struct Colors {
    const uint32_t *begin, *end, *capacity;
};

template <typename T>
T original(const char* library, const char* symbol) {
    void* handle = dlopen(library, RTLD_NOW);
    auto fn = handle ? reinterpret_cast<T>(dlsym(handle, symbol)) : nullptr;
    if (!fn) __android_log_assert("missing original", LOG_TAG, "%s", symbol);
    return fn;
}

// The decoder fields and component name below are private to these builds.
// Check all three GNU build IDs together before changing either decision.
bool supported() {
    static const bool enabled = [] {
        char platform[PROP_VALUE_MAX]{};
        __system_property_get("ro.board.platform", platform);
        if (strcmp(platform, "msmnile") != 0 && strcmp(platform, "sdm845") != 0)
            return false;

        unsigned found = 0;
        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) {
            auto& mask = *static_cast<unsigned*>(data);
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                auto p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
                const auto end = p + ph.p_filesz;
                while (end - p >= static_cast<ptrdiff_t>(sizeof(Elf32_Nhdr))) {
                    Elf32_Nhdr note;
                    memcpy(&note, p, sizeof(note));
                    p += sizeof(note);
                    const uint64_t namesz = (uint64_t(note.n_namesz) + 3) & ~3ULL;
                    const uint64_t descsz = (uint64_t(note.n_descsz) + 3) & ~3ULL;
                    if (namesz + descsz > static_cast<uint64_t>(end - p)) break;
                    if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                        note.n_descsz == 16 && !memcmp(p, "GNU", 4)) {
                        const auto id = p + namesz;
                        // libqcodec2_v4l2codec, libqcodec2_core, libqcodec2_utils
                        if (!memcmp(id, "\x4e\x73\x5d\x19\xc7\x40\xb6\xd9\x3a\x62\xa9\xe6\xdb\x40\x8d\x36", 16)) mask |= 1;
                        if (!memcmp(id, "\xe5\x80\xe0\xfd\x06\xa7\xae\x88\x57\x83\x1c\x68\x44\x5f\xc9\x4e", 16)) mask |= 2;
                        if (!memcmp(id, "\x8e\x8c\xff\xeb\x13\xee\x91\x7c\x8d\x18\x81\xf2\xfe\xd5\x44\xf7", 16)) mask |= 4;
                    }
                    p += namesz + descsz;
                }
            }
            return 0;
        }, &found);
        __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "MPEG2 UBWC workaround %s (mask %u)",
                            found == 7 ? "enabled" : "disabled", found);
        return found == 7;
    }();
    return enabled;
}
}  // namespace

// This virtual method selects the capture FourCC. Depth zero means 8-bit.
extern "C" int selectFormat(uint8_t*, unsigned) EXPORT(SELECT_OPB);
int selectFormat(uint8_t* decoder, unsigned depth) {
    static auto fn = original<decltype(&selectFormat)>("libqcodec2_v4l2codec.so", SELECT_OPB);
    if (depth == 0 && supported() && !memcmp(decoder + 0xd8, "MPG2", 4)) {
        memcpy(decoder + 0x11c, "Q128", 4);
        return 0;
    }
    return fn(decoder, depth);
}

// ARM passes the non-trivial shared_ptr by invisible reference. Forward it
// unchanged. Scope the conversion hint to this callback, including nesting.
extern "C" int outputsDone(uint8_t*, void*) EXPORT(OUTPUTS_DONE);
int outputsDone(uint8_t* component, void* info) {
    static auto fn = original<decltype(&outputsDone)>("libqcodec2_core.so", OUTPUTS_DONE);
    if (!supported()) return fn(component, info);
    const bool previous = mpegOutput;
    const auto name = component + 0x30;
    const char* s = reinterpret_cast<const char*>(name + 1);
    if (*name & 1) memcpy(&s, name + 8, sizeof(s));  // libc++ long string
    mpegOutput = s && !strncmp(s, "mpeg2D_", 7);  // excludes mpeg2DSec
    int status = fn(component, info);
    mpegOutput = previous;
    return status;
}

// The core immediately copies this list. Extend a thread-local copy so
// concurrent codecs keep their original capabilities. The core converts
// only when the requested destination appears in the returned list.
extern "C" const Colors* colors(const void*, uint32_t) EXPORT(CONVERSIONS);
const Colors* colors(const void* caps, uint32_t source) {
    static auto fn = original<decltype(&colors)>("libqcodec2_utils.so", CONVERSIONS);
    const Colors* result = fn(caps, source);
    if (!mpegOutput || source != kUbwc || !result) return result;
    static thread_local uint32_t values[32];
    static thread_local Colors extended;
    size_t n = 0;
    for (auto p = result->begin; p != result->end; ++p) {
        if (n + 1 >= sizeof(values) / sizeof(values[0]) || *p == kLinear) return result;
        values[n++] = *p;
    }
    values[n++] = kLinear;
    extended = {values, values + n, values + n};
    return &extended;
}
