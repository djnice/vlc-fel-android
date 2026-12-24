/*
 *  Copyright (C) 2026 djnice <djnice@freemail.hu>
 *  Copyright (C) 2026 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * Dolby Vision profile 7 FEL composition on Android with an Amlogic S5
 * (S928X), player independent (see dvfelplay.h). The Android counterpart
 * of CAMLDvFel (CoreELEC).
 *
 * The player's MediaCodec decodes the base layer; dvfp_filter() rewrites the
 * RPU to profile 8.1 with a no-op mapping and keeps the original RPU and the
 * EL NAL units of the access unit. The dvfel kernel module, routed in after
 * the video composer (video_composer.0 -> dvfel -> video_render.0), hands
 * every decoded base layer frame to the GPU thread here, which composes it
 * with the enhancement layer and the original RPU mapping.
 *
 * EL decoding: a second MediaCodec instance (the Amlogic HEVC decoder) renders
 * into an AImageReader; every output buffer carries the decoder's 10-bit AFBC
 * frame, which dvfel decompresses into a linear buffer of the EL pool
 * (DVFEL_IOC_EL_IMPORT) for the GPU.
 *
 * Pairing: the frame timestamp seen by the kernel is the video composer's
 * display time, not the packet pts. The kernel reports the rpu_data_crc32 of
 * the RPU the decoder got with the frame instead; each access unit's sent RPU
 * CRC is filed with its pts, and a frame takes the earliest pending pts with
 * its CRC (frames arrive in display order).
 *
 * Amlogic S905X4 (SC2, the dvfel SC2 module): the SoC's Dolby Vision core
 * composes BL + EL itself. The base layer keeps its profile 7 RPU, there is no
 * GPU work; every EL picture goes to the kernel (DVFEL_IOC_SC2_EL_QUEUE) with
 * the pts of its frame and its image back to the reader at once with a release
 * fence, and every base layer access unit is reported (DVFEL_IOC_SC2_BL_HINT):
 * the kernel pairs the frames the Dolby Vision driver processes (see
 * dvfel_sc2_uapi.h).
 */

#include "dvfelplay.h"

#include "dvfel_sc2_uapi.h"
#include "dvfel_uapi.h"
#include "dvfel_zidoo_uapi.h"
#include "felgpu.h"
#include "hdr10plus.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl32.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/looper.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <libdovi/rpu_parser.h>

#ifndef DRM_FORMAT_ABGR8888
#define DRM_FORMAT_ABGR8888 0x34324241 /* 'AB24' */
#endif
#ifndef DRM_FORMAT_ABGR2101010
#define DRM_FORMAT_ABGR2101010 0x30334241 /* 'AB30' */
#endif

#define DVFP_VERSION "2026.12.24.1"

namespace
{
constexpr const char* DVFEL_DEV = "/dev/dvfel";
// the kernel module shows the composed frames directly from this version on
constexpr const char* MIN_MODULE = "2026.10.06.2";
// 4: with the lead time (DVFEL_IOC_SET_LEAD) more frames are in the chain
constexpr int GPU_BUFFERS = 4;
constexpr int EL_TAPS = 6;             // Lanczos-3, see felgpu.h
constexpr int EL_WAIT_MS = 80;         // wait for the EL frame of a job (the kernel waits 150)
// packets are fed well ahead of display; EL decoding is paced to stay at most
// EL_LEAD_US ahead of the frame the kernel asked for last
constexpr int64_t EL_LEAD_US = 350000;
constexpr size_t MAX_EL_QUEUE = 400;   // compressed EL packets
constexpr size_t MAX_CRC = 2048;       // packets waiting for their frame
constexpr size_t MAX_META = 512;       // RPU mappings kept for frames without EL
constexpr size_t CRC_SEARCH = 64;      // pending packets a frame may skip (dropped frames)
constexpr int64_t PTS_TOLERANCE_US = 1000;
constexpr int EL_POOL = 12;

// hardware EL decoder: renders into an AImageReader (at most 2 images, the
// decoder allows 12 output buffers in all); the dma-buf of each image
// carries the decoder frame. The first decoder of the list that the system
// has is used: OMX (Dune HD firmwares, Android 11), then Codec2 (Android 14
// firmwares, djnice/vlc-fel-android#9)
constexpr const char* HW_EL_CODECS[] = {"OMX.amlogic.hevc.decoder.awesome2", "c2.amlogic.hevc.decoder"};
constexpr int HW_EL_IMAGES = 2;
// SC2 (S905X4): the Dolby Vision core composes. Each EL picture goes to the
// kernel and its image back to the reader at once, with a release fence: the
// decoder decodes into the buffer again only after the display. The decoder
// has 12 output buffers in all: the reader gets 3 images (4: the decoder
// cannot allocate its buffers)
constexpr int SC2_EL_IMAGES = 3;
constexpr const char* PROP_SC2_IMAGES = "debug.dvfp.sc2_images"; // test: SC2_EL_IMAGES
// EL pictures the kernel holds (queued ahead of their frames, on display)
constexpr int SC2_EL_AHEAD = 4;
// the pictures in the decoder and the ones with the kernel stay below the 12
// buffers, or the decoder waits for a fence (1 s) and then decodes into a
// buffer still on display (seen in a pause)
constexpr int SC2_EL_BUFFERS = 8; // 6: the decoder gives no output, 10: more fence waits
constexpr const char* PROP_SC2_BUFFERS = "debug.dvfp.sc2_buffers"; // test: SC2_EL_BUFFERS
// the SC2 kernel module this library talks to
constexpr const char* MIN_MODULE_SC2 = "2026.10.25.2";
constexpr int HW_EL_IMAGE_WAIT_MS = 40;
// a picture still in the EL decoder this far (us) behind its latest output
// will not come out any more (dropped by the decoder as broken)
constexpr int64_t EL_LOST_US = 1000000;
// no input buffer and no output for this long: the EL decoder is stuck, it is flushed
constexpr int EL_STALL_MS = 1500;
// render time snapping: a frame this close (in vsync periods) to the middle
// between two vsyncs keeps the cadence of the previous frame (1 ms jitter of
// the desired times is 0.024 period at 24 Hz, 0.06 at 60 Hz)
constexpr double SNAP_CHAIN_ZONE = 0.15;
// A frame is shown at its vsync when it is queued before the display takes the
// frames of that vsync, about 2 ms after the vsync before it (Z9X 8K). Frames
// queued right at that moment go one vsync or the other by the jitter of their
// release: two in one vsync (one dropped), none in the next. This long before
// it is safe (the release jitters by up to 6 ms).
constexpr int64_t LATCH_MARGIN_NS = 12000000;
// the player's release before the desired time until it is measured
constexpr int64_t LATCH_LEAD_NS = 44500000;

// test switches (adb shell setprop ...), read once a second while composing
constexpr const char* PROP_DITHER = "debug.dvfp.dither";   // 0 round, 1 dither (default), 2 half
constexpr const char* PROP_PATTERN = "debug.dvfp.pattern"; // 1: grey ramps
constexpr const char* PROP_DEMO = "debug.dvfp.demo";       // 1: left half composed only
constexpr const char* PROP_NOGPU = "debug.dvfp.nogpu";     // 1: dvfel path without GPU work
// 0: the buffers imported as RGBA8, 2: as if the driver had refused RGB10_A2 (tests); read at a playback's start
constexpr const char* PROP_RGB10 = "debug.dvfp.rgb10";
constexpr const char* PROP_PROFILE = "debug.dvfp.profile"; // 1: GPU pass times every 5 s to the log, 2: frame times only
constexpr const char* PROP_NICE = "debug.dvfp.nice";       // nice value of the GPU and EL threads (test)
constexpr const char* PROP_DUMP = "debug.dvfp.dump";       // n: dump n composed frames for tools/felbench
constexpr const char* PROP_LEAD = "debug.dvfp.lead_ms";    // lead time (test), default: the module's out_lead_ms
constexpr const char* PROP_VSYNC = "debug.dvfp.vsync";     // 1: render time snapping statistics every second
constexpr const char* PROP_SNAP_CHAIN = "debug.dvfp.snap_chain"; // 0: the nearest vsync only (test)
constexpr const char* PROP_LATCH = "debug.dvfp.latch";           // 0: no safe distance to the display's latch (test)
constexpr const char* PROP_SNAP_PHASE = "debug.dvfp.snap_phase"; // us: frames put this far after a slot border (test)

// ---------------------------------------------------------------------------
// logging

std::mutex g_logLock;
dvfp_log_fn g_logFn = nullptr;
void* g_logOpaque = nullptr;

// debug.dvfp.udplog ip:port: every log line also as a UDP datagram there (a
// box without adb: the player's logcat is its own), read when the process loads
struct UdpLog
{
  int fd{-1};
  sockaddr_in to{};
  UdpLog()
  {
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.dvfp.udplog", v) <= 0)
      return;
    char* colon = strchr(v, ':');
    if (!colon)
      return;
    *colon = 0;
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(atoi(colon + 1)));
    if (inet_pton(AF_INET, v, &to.sin_addr) == 1)
      fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  }
  void Send(int level, const char* msg) const
  {
    if (fd < 0)
      return;
    char line[600];
    static const char tag[] = "DIWE";
    const int n = snprintf(line, sizeof(line), "%.3f dvfelplay %c: %s\n", NowSec(), tag[std::clamp(level, 0, 3)], msg);
    sendto(fd, line, std::min<size_t>(n > 0 ? n : 0, sizeof(line) - 1), 0, reinterpret_cast<const sockaddr*>(&to),
           sizeof(to));
  }
  static double NowSec()
  {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
  }
};

__attribute__((format(printf, 2, 3))) void Log(int level, const char* fmt, ...)
{
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  static const UdpLog udp;
  udp.Send(level, msg);
  std::lock_guard<std::mutex> lock(g_logLock);
  if (g_logFn)
  {
    g_logFn(g_logOpaque, level, msg);
    return;
  }
  static const int prio[] = {ANDROID_LOG_DEBUG, ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR};
  __android_log_write(prio[std::clamp(level, 0, 3)], "dvfelplay", msg);
}
#define LOGD(...) Log(DVFP_LOG_DEBUG, __VA_ARGS__)
#define LOGI(...) Log(DVFP_LOG_INFO, __VA_ARGS__)
#define LOGW(...) Log(DVFP_LOG_WARN, __VA_ARGS__)
#define LOGE(...) Log(DVFP_LOG_ERROR, __VA_ARGS__)

// ---------------------------------------------------------------------------
// ION (Android 4.12+ kernel API); the frame buffers must be physically
// contiguous for the kernel's VICP: the codec_mm CMA heap

constexpr const char* ION_DEV = "/dev/ion";
constexpr const char* ION_HEAP = "codec_mm_cma";
struct ion_allocation_data
{
  uint64_t len;
  uint32_t heap_id_mask;
  uint32_t flags;
  uint32_t fd;
  uint32_t unused;
};
struct ion_heap_data
{
  char name[32];
  uint32_t type;
  uint32_t heap_id;
  uint32_t reserved0;
  uint32_t reserved1;
  uint32_t reserved2;
};
struct ion_heap_query
{
  uint32_t cnt;
  uint32_t reserved0;
  uint64_t heaps;
  uint32_t reserved1;
  uint32_t reserved2;
};
#define ION_IOC_MAGIC 'I'
#define ION_IOC_ALLOC _IOWR(ION_IOC_MAGIC, 0, struct ion_allocation_data)
#define ION_IOC_HEAP_QUERY _IOWR(ION_IOC_MAGIC, 8, struct ion_heap_query)

// heap id of ION_HEAP, -1 if missing
int IonHeapId(int ion)
{
  ion_heap_query q{};
  if (ioctl(ion, ION_IOC_HEAP_QUERY, &q) < 0 || !q.cnt)
    return -1;
  std::vector<ion_heap_data> heaps(q.cnt);
  q.heaps = reinterpret_cast<uintptr_t>(heaps.data());
  if (ioctl(ion, ION_IOC_HEAP_QUERY, &q) < 0)
    return -1;
  for (uint32_t i = 0; i < q.cnt && i < heaps.size(); i++)
    if (!strncmp(heaps[i].name, ION_HEAP, sizeof(heaps[i].name)))
      return static_cast<int>(heaps[i].heap_id);
  return -1;
}

int IonAlloc(int ion, int heapId, size_t len)
{
  ion_allocation_data a{};
  a.len = len;
  a.heap_id_mask = 1u << heapId;
  // the Amlogic codec_mm heap allocates only with ION_FLAG_EXTEND_MESON_HEAP;
  // uncached otherwise: written by VICP and the GPU
  a.flags = 1u << 30;
  return ioctl(ion, ION_IOC_ALLOC, &a) < 0 ? -1 : static_cast<int>(a.fd);
}

// ---------------------------------------------------------------------------
// helpers

std::string ReadLine(const char* path)
{
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}

// an Amlogic S905X4 (SC2): FEL composition by the SoC's Dolby Vision core
// (the dvfel SC2 module), not on the GPU
bool IsSc2()
{
  static const bool sc2 = [] {
    char v[PROP_VALUE_MAX] = {};
    return __system_property_get("ro.board.platform", v) > 0 && !strcmp(v, "sc2");
  }();
  return sc2;
}

// The Zidoo branch (DVFP_ZIDOO, CMake option, default on): left out of the
// builds for a single firmware that never has it (the Dune HD plugin)
#if DVFP_ZIDOO
static_assert(sizeof(dvfel_zidoo_caps) == 48, "QUERY_CAPS size");
static_assert(sizeof(dvfel_zidoo_el) == 32, "EL_CONTROL size");
static_assert(DVFEL_ZIOC_QUERY_CAPS == 0x80304605u && DVFEL_ZIOC_ARM_V4L2 == 0xc0084608u &&
                  DVFEL_ZIOC_DISARM == 0x40084607u && DVFEL_ZIOC_BEGIN == 0x40084609u &&
                  DVFEL_ZIOC_EL_CONTROL == 0x4020460au,
              "Zidoo aml_dvfel ioctl codes");

// the capabilities of the Zidoo firmware's aml_dvfel module; false if this is
// not one (our own dvfel module has no QUERY_CAPS: its 5 is WAIT_JOB2)
bool ZidooCaps(int dev, dvfel_zidoo_caps& caps)
{
  caps = {};
  return ioctl(dev, DVFEL_ZIOC_QUERY_CAPS, &caps) == 0 && caps.version == 1;
}

// a Zidoo firmware (Z9X 8K): its own aml_dvfel module with the V4L2 transport
// and hardware EL decoding; FEL composition without root, through the Dolby
// Vision MediaCodec decoder (see dvfel_zidoo_uapi.h)
bool IsZidoo()
{
  static const bool zidoo = [] {
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get("ro.board.platform", v) <= 0 || strcmp(v, "s5") ||
        access("/sys/module/aml_dvfel", F_OK) != 0)
      return false;
    const int dev = open(DVFEL_DEV, O_RDWR | O_CLOEXEC);
    if (dev < 0)
      return false;
    dvfel_zidoo_caps caps;
    const bool ok = ZidooCaps(dev, caps);
    close(dev);
    if (!ok)
      return false;
    const uint32_t need = DVFEL_ZCAP_BASE | DVFEL_ZCAP_V4L2 | DVFEL_ZCAP_HW_EL;
    const bool usable = (caps.features & need) == need;
    LOGI("Zidoo aml_dvfel: features %#x, up to %ux%u, %u buffer sets%s", caps.features, caps.max_width,
         caps.max_height, caps.max_bufs, usable ? "" : ": no V4L2 transport or hardware EL, not used");
    return usable;
  }();
  return zidoo;
}

// The decoder's frames carry the MediaCodec presentation times (what the
// session's jobs are matched by) only with vendor.media.mediahal.videodec.usepts=1.
// Firmware v1.3.67 set it for good; v1.3.80 does not (it has
// ro.vendor.zidoo.video.session_usepts for its own player), and FEL stopped at
// the second frame. Set here for the FEL playback, the value before it back
// at its end; where it cannot be set: the 8.1 conversion, as before.
static constexpr const char* USEPTS_PROP = "vendor.media.mediahal.videodec.usepts";
static std::mutex g_usePtsLock;
static int g_usePtsUsers = 0;
static bool g_usePtsSet = false;  // set to 1 here (not the firmware's)
static std::string g_usePtsBefore; // its value before

static std::string PropValue(const char* name)
{
  char v[PROP_VALUE_MAX] = {};
  __system_property_get(name, v);
  return v;
}

// the property set and read back (the property service answers asynchronously)
static bool SetPropChecked(const char* name, const std::string& value)
{
  if (__system_property_set(name, value.c_str()) != 0)
    return false;
  for (int i = 0; i < 50; i++)
  {
    if (PropValue(name) == value)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}

// usepts is 1 or can be made so (tried, and put back)
static bool ZidooUsePtsPossible()
{
  std::lock_guard<std::mutex> lock(g_usePtsLock);
  const std::string now = PropValue(USEPTS_PROP);
  if (now == "1" || g_usePtsSet)
    return true;
  if (!SetPropChecked(USEPTS_PROP, "1"))
  {
    LOGW("Zidoo FEL needs %s=1 (it is '%s', session_usepts '%s') and it cannot be set", USEPTS_PROP, now.c_str(),
         PropValue("ro.vendor.zidoo.video.session_usepts").c_str());
    return false;
  }
  SetPropChecked(USEPTS_PROP, now);
  return true;
}

// for a FEL session: usepts 1 (set here if it was not)
static bool ZidooUsePtsAcquire()
{
  std::lock_guard<std::mutex> lock(g_usePtsLock);
  if (g_usePtsUsers++ > 0 || PropValue(USEPTS_PROP) == "1")
    return true;
  g_usePtsBefore = PropValue(USEPTS_PROP);
  if (!SetPropChecked(USEPTS_PROP, "1"))
  {
    g_usePtsUsers--;
    LOGW("%s cannot be set to 1: no FEL composition", USEPTS_PROP);
    return false;
  }
  g_usePtsSet = true;
  LOGI("%s set to 1 for the FEL playback (it was '%s')", USEPTS_PROP, g_usePtsBefore.c_str());
  return true;
}

// the FEL session's end: the value before it back (when it was set here)
static void ZidooUsePtsRelease()
{
  std::lock_guard<std::mutex> lock(g_usePtsLock);
  if (g_usePtsUsers <= 0 || --g_usePtsUsers > 0 || !g_usePtsSet)
    return;
  g_usePtsSet = false;
  if (SetPropChecked(USEPTS_PROP, g_usePtsBefore))
    LOGI("%s back to '%s'", USEPTS_PROP, g_usePtsBefore.c_str());
  else
    LOGW("%s could not be set back to '%s'", USEPTS_PROP, g_usePtsBefore.c_str());
}
#else
bool IsZidoo()
{
  return false;
}
static void ZidooUsePtsRelease()
{
}
#endif

int64_t NowNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int PropInt(const char* name, int fallback)
{
  char v[PROP_VALUE_MAX] = {};
  if (__system_property_get(name, v) <= 0)
    return fallback;
  char* end = nullptr;
  const long n = strtol(v, &end, 10);
  return end != v ? static_cast<int>(n) : fallback;
}

// a file in the app's internal files dir: the player's menu switches the demo
// mode with dvfp_demo ("1" / "0"); dvfp_fel exists while the FEL composition
// runs (the menu shows the switch then)
std::string AppFile(const char* name)
{
  static const std::string dir = [] {
    std::string pkg = ReadLine("/proc/self/cmdline");
    pkg = pkg.substr(0, pkg.find('\0'));
    pkg = pkg.substr(0, pkg.find(':'));
    return "/data/data/" + pkg + "/files/";
  }();
  return dir + name;
}

// the menu's demo mode: 1 on, 0 off, -1 not set
int DemoFile()
{
  FILE* f = fopen(AppFile("dvfp_demo").c_str(), "r");
  if (!f)
    return -1;
  const int c = fgetc(f);
  fclose(f);
  return c == '1' ? 1 : c == '0' ? 0 : -1;
}

// test dumps: <external files dir of the app>/dvfp_dump
std::string DumpDir()
{
  std::string pkg = ReadLine("/proc/self/cmdline");
  pkg = pkg.substr(0, pkg.find('\0'));
  pkg = pkg.substr(0, pkg.find(':'));
  const std::string dir = "/sdcard/Android/data/" + pkg + "/files/dvfp_dump";
  mkdir(("/sdcard/Android/data/" + pkg + "/files").c_str(), 0770);
  mkdir(dir.c_str(), 0770);
  return dir;
}

// the first size bytes of a dma-buf of len bytes to a file
bool DumpFd(const std::string& path, int fd, size_t len, size_t size)
{
  void* p = mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED)
    return false;
  FILE* f = fopen(path.c_str(), "wb");
  const bool ok = f && fwrite(p, 1, size, f) == size;
  if (f)
    fclose(f);
  munmap(p, len);
  return ok;
}

// the calling thread's nice value from PROP_NICE (unset: unchanged)
void SetThreadNice(const char* what)
{
  const int nice = PropInt(PROP_NICE, INT_MIN);
  if (nice == INT_MIN)
    return;
  const int r = setpriority(PRIO_PROCESS, gettid(), nice);
  LOGI("%s thread nice %d: %s", what, nice, r ? strerror(errno) : "set");
}

double Fixed(int64_t ipart, uint64_t fpart, uint64_t denom)
{
  return static_cast<double>(ipart) + std::ldexp(static_cast<double>(fpart), -static_cast<int>(denom));
}

// original (profile 7) RPU -> composition metadata; nullptr if not usable
std::shared_ptr<felgpu_meta> ParseRpu(const uint8_t* nal, size_t size,
                                      const std::shared_ptr<felgpu_meta>& prev)
{
  DoviRpuOpaque* rpu = dovi_parse_unspec62_nalu(nal, size);
  if (!rpu)
    return nullptr;

  std::shared_ptr<felgpu_meta> meta;
  const DoviRpuDataHeader* hdr = dovi_rpu_get_header(rpu);
  const DoviRpuDataMapping* map = hdr ? dovi_rpu_get_data_mapping(rpu) : nullptr;

  if (hdr && !map && hdr->use_prev_vdr_rpu_flag)
  {
    meta = prev;
  }
  else if (hdr && map && hdr->coefficient_data_type == 0)
  {
    const uint64_t denom = hdr->coefficient_log2_denom;
    meta = std::make_shared<felgpu_meta>();
    felgpu_meta& m = *meta;
    std::memset(&m, 0, sizeof(m));
    m.bl_bits = static_cast<int>(hdr->bl_bit_depth_minus8) + 8;
    m.el_bits = static_cast<int>(hdr->el_bit_depth_minus8) + 8;
    m.use_el = !hdr->disable_residual_flag && map->nlq_method_idc == 0 && map->nlq;

    for (int c = 0; c < 3 && meta; c++)
    {
      const DoviReshapingCurve& cv = map->curves[c];
      const int n = static_cast<int>(cv.num_pivots_minus2) + 2;
      if (n > FELGPU_MAX_PIECES + 1 || cv.pivots.len < static_cast<size_t>(n))
      {
        meta = nullptr;
        break;
      }
      m.npiv[c] = n;
      int acc = 0;
      for (int i = 0; i < n; i++) // pivots are coded as deltas
        m.pivots[c][i] = acc += cv.pivots.data[i];

      for (int k = 0; k < n - 1; k++)
      {
        m.mapping[c][k] = cv.mapping_idc;
        if (cv.mapping_idc == 0 && cv.polynomial)
        {
          const DoviPolynomialCurve& p = *cv.polynomial;
          const int order = static_cast<int>(p.poly_order_minus1.data[k]) + 1;
          for (int j = 0; j <= order && j < 3; j++)
            m.poly[c][k][j] = Fixed(p.poly_coef_int.list[k]->data[j], p.poly_coef.list[k]->data[j], denom);
        }
        else if (cv.mapping_idc == 1 && cv.mmr)
        {
          const DoviMMRCurve& r = *cv.mmr;
          const int order = r.mmr_order_minus1.data[k] + 1;
          m.mmr_order[c][k] = order;
          m.mmr_const[c][k] = Fixed(r.mmr_constant_int.data[k], r.mmr_constant.data[k], denom);
          for (int o = 0; o < order && o < 3; o++)
            for (int t = 0; t < 7; t++)
              m.mmr[c][k][o][t] = Fixed(r.mmr_coef_int.list[k]->list[o]->data[t],
                                        r.mmr_coef.list[k]->list[o]->data[t], denom);
        }
        else
        {
          meta = nullptr;
          break;
        }
      }
      if (meta && m.use_el)
      {
        const DoviRpuDataNlq& q = *map->nlq;
        m.nlq_offset[c] = q.nlq_offset[c];
        m.nlq_slope[c] = Fixed(q.linear_deadzone_slope_int[c], q.linear_deadzone_slope[c], denom);
        m.nlq_thresh[c] = Fixed(q.linear_deadzone_threshold_int[c], q.linear_deadzone_threshold[c], denom);
        m.nlq_max[c] = Fixed(q.vdr_in_max_int[c], q.vdr_in_max[c], denom);
      }
    }
  }

  // level 1 and the level 5 active area for the demo mode measurement; they
  // change per frame, also when the mapping is reused from the previous RPU
  if (meta)
  {
    int l1Max = -1, l1Avg = -1;
    int l5[4] = {-1, -1, -1, -1};
    const DoviVdrDmData* dm = dovi_rpu_get_vdr_dm_data(rpu);
    if (dm && dm->dm_data.level1)
    {
      l1Max = dm->dm_data.level1->max_pq;
      l1Avg = dm->dm_data.level1->avg_pq;
    }
    // all zero offsets are often written for letterboxed titles too: the
    // bars are then found in the picture
    if (dm && dm->dm_data.level5 &&
        (dm->dm_data.level5->active_area_left_offset || dm->dm_data.level5->active_area_right_offset ||
         dm->dm_data.level5->active_area_top_offset || dm->dm_data.level5->active_area_bottom_offset))
    {
      l5[0] = dm->dm_data.level5->active_area_left_offset;
      l5[1] = dm->dm_data.level5->active_area_right_offset;
      l5[2] = dm->dm_data.level5->active_area_top_offset;
      l5[3] = dm->dm_data.level5->active_area_bottom_offset;
    }
    if (dm)
      dovi_rpu_free_vdr_dm_data(dm);
    if (meta == prev && (meta->l1_max_pq != l1Max || meta->l1_avg_pq != l1Avg ||
                         std::memcmp(meta->l5, l5, sizeof(l5)) != 0))
      meta = std::make_shared<felgpu_meta>(*prev);
    meta->l1_max_pq = l1Max;
    meta->l1_avg_pq = l1Avg;
    std::memcpy(meta->l5, l5, sizeof(l5));
  }

  if (map)
    dovi_rpu_free_data_mapping(map);
  if (hdr)
    dovi_rpu_free_header(hdr);
  dovi_rpu_free(rpu);
  return meta;
}

// SMPTE ST 2084, 12-bit PQ code -> cd/m^2
float PqNits(int code)
{
  const double m1 = 0.1593017578125, m2 = 78.84375;
  const double c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
  const double e = std::pow(std::max(code, 0) / 4095.0, 1.0 / m2);
  return static_cast<float>(10000.0 * std::pow(std::max(e - c1, 0.0) / (c2 - c3 * e), 1.0 / m1));
}

std::string Nits(float v, bool sign = false)
{
  char s[24];
  if (std::fabs(v) < 10.0f)
    snprintf(s, sizeof(s), "%.1f", std::fabs(v));
  else
    snprintf(s, sizeof(s), "%ld", std::lround(std::fabs(v)));
  return std::string(sign ? (v < 0.0f ? "-" : "+") : (v < 0.0f ? "-" : "")) + s;
}

// demo mode: the measured L1 of both pictures, the RPU's own and the measured
// area at the top of each half, see felgpu_get_stats
void SetDemoOverlay(felgpu* fel, const felgpu_stats& s, const felgpu_meta& m)
{
  const float* n = s.nits;
  const char* src = s.source == FELGPU_AREA_L5 ? "L5" : s.source == FELGPU_AREA_DETECTED ? "AUTO" : "FULL";
  char area[48];
  snprintf(area, sizeof(area), "AREA %dX%d %s", s.x1 - s.x0, s.y1 - s.y0, src);
  felgpu_set_overlay(fel, 0, ("FEL  MAX " + Nits(n[0]) + "  AVG " + Nits(n[1]) + " NIT").c_str());
  felgpu_set_overlay(fel, 1, m.l1_max_pq < 0 ? "RPU L1  -"
                                             : ("RPU L1  MAX " + Nits(PqNits(m.l1_max_pq)) + "  AVG " +
                                                Nits(PqNits(m.l1_avg_pq)) + " NIT")
                                                   .c_str());
  felgpu_set_overlay(fel, 2, area);
  felgpu_set_overlay(fel, 3, ("BL   MAX " + Nits(n[2]) + "  AVG " + Nits(n[3]) + " NIT").c_str());
  felgpu_set_overlay(fel, 4, ("FEL-BL  MAX " + Nits(n[0] - n[2], true) + "  AVG " +
                              Nits(n[1] - n[3], true) + " NIT")
                                 .c_str());
}

// NAL unit payload without the emulation prevention bytes (00 00 03)
std::vector<uint8_t> Unescape(const uint8_t* nal, size_t size)
{
  std::vector<uint8_t> out;
  out.reserve(size);
  int zeros = 0;
  for (size_t i = 0; i < size; i++)
  {
    const uint8_t b = nal[i];
    if (zeros >= 2 && b == 3)
    {
      zeros = 0;
      continue;
    }
    zeros = b ? 0 : zeros + 1;
    out.push_back(b);
  }
  return out;
}

// rpu_data_crc32 of an RPU NAL unit (without start code) as the dvfel kernel
// module reports it: the 32 bits before the RBSP stop bit byte 0x80. The
// decoder hands the kernel the RPU already unescaped, and the module removes
// 00 00 03 once more: a CRC that starts with 03 after two zero bytes comes as
// 00..., so the same is done here.
bool RpuTailCrc(const uint8_t* nal, size_t size, uint32_t& crc)
{
  const std::vector<uint8_t> rbsp = Unescape(nal, size);
  uint8_t win[5] = {}, last[5] = {};
  uint32_t n = 0;
  int zeros = 0;
  bool have = false;
  for (const uint8_t b : rbsp)
  {
    if (zeros >= 2 && b == 3)
    {
      zeros = 0;
      continue;
    }
    zeros = b ? 0 : zeros + 1;
    std::memmove(win, win + 1, 4);
    win[4] = b;
    n++;
    if (b && n >= 5)
    {
      std::memcpy(last, win, 5);
      have = true;
    }
  }
  if (!have || last[4] != 0x80)
    return false;
  crc = (uint32_t(last[0]) << 24) | (uint32_t(last[1]) << 16) | (uint32_t(last[2]) << 8) | last[3];
  return true;
}

// HEVC NAL unit types of an Annex-B access unit: the first slice's type
// (-1 without slices) and whether it ends a coded video sequence
void ScanNals(const std::vector<uint8_t>& au, int& vclType, bool& endOfSeq)
{
  vclType = -1;
  endOfSeq = false;
  for (size_t i = 0; i + 4 < au.size(); i++)
  {
    if (au[i] != 0 || au[i + 1] != 0 || au[i + 2] != 1)
      continue;
    // like FFmpeg, skip invalid NAL units (forbidden bit, temporal id 0)
    // and other layers; some EL tracks carry such stray units
    const uint8_t h0 = au[i + 3], h1 = au[i + 4];
    const int layer = ((h0 & 1) << 5) | (h1 >> 3);
    if ((h0 & 0x80) || layer != 0 || (h1 & 7) == 0)
    {
      i += 3;
      continue;
    }
    const int type = (h0 >> 1) & 0x3f;
    if (type < 32 && vclType < 0)
      vclType = type;
    else if (type == 36 || type == 37) // end of sequence / bitstream
      endOfSeq = true;
    i += 3;
  }
}

// calls fn(nal, size) for each NAL unit (without start code) of an Annex-B
// buffer; trailing zero bytes (of a following 4-byte start code) are not part
// of the unit
template<typename F>
void ForEachNal(const uint8_t* p, size_t size, F fn)
{
  size_t i = 0;
  // the first start code
  while (i + 3 <= size && !(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1))
    i++;
  while (i + 3 <= size)
  {
    const size_t start = i + 3;
    size_t j = start;
    while (j + 3 <= size && !(p[j] == 0 && p[j + 1] == 0 && p[j + 2] == 1))
      j++;
    size_t end = j + 3 <= size ? j : size;
    while (end > start && p[end - 1] == 0)
      end--;
    if (end > start)
      fn(p + start, end - start);
    i = j;
  }
}

constexpr int NalType(const uint8_t* nal)
{
  return (nal[0] >> 1) & 0x3f;
}

// NDK functions newer than the minimum API level of some players, loaded at
// run time
struct NdkImageApi
{
  struct NativeHandle
  {
    int version, numFds, numInts;
    int data[0];
  };
  media_status_t (*newWithUsage)(int32_t, int32_t, int32_t, uint64_t, int32_t, AImageReader**);
  media_status_t (*getHardwareBuffer)(const AImage*, AHardwareBuffer**);
  const NativeHandle* (*getNativeHandle)(const AHardwareBuffer*); // LL-NDK

  bool Load()
  {
    void* media = dlopen("libmediandk.so", RTLD_NOW);
    void* window = dlopen("libnativewindow.so", RTLD_NOW);
    if (!media || !window)
      return false;
    newWithUsage = reinterpret_cast<decltype(newWithUsage)>(dlsym(media, "AImageReader_newWithUsage"));
    getHardwareBuffer =
        reinterpret_cast<decltype(getHardwareBuffer)>(dlsym(media, "AImage_getHardwareBuffer"));
    getNativeHandle = reinterpret_cast<decltype(getNativeHandle)>(
        dlsym(window, "AHardwareBuffer_getNativeHandle"));
    return newWithUsage && getHardwareBuffer && getNativeHandle;
  }
};
constexpr int32_t AIMAGE_FORMAT_PRIVATE_ = 0x22;
constexpr uint64_t AHB_USAGE_GPU_SAMPLED_IMAGE = 1ULL << 8;

// std::map lookup of the entry closest to pts, within the tolerance
template<typename T>
typename std::map<int64_t, T>::iterator FindPts(std::map<int64_t, T>& m, int64_t pts)
{
  auto it = m.lower_bound(pts - PTS_TOLERANCE_US);
  if (it != m.end() && std::llabs(it->first - pts) <= PTS_TOLERANCE_US)
    return it;
  return m.end();
}

constexpr uint8_t START_CODE[] = {0, 0, 0, 1};

// ---------------------------------------------------------------------------
// display vsync tracking (AChoreographer on a looper thread of its own)

class VsyncTracker
{
public:
  static VsyncTracker& Get()
  {
    static VsyncTracker* t = new VsyncTracker(); // lives with the process
    return *t;
  }

  // The frames released only shortly ahead (a Zidoo's FEL: its decoder hands
  // them out composed, about 40 ms ahead of their time): at 24 Hz the release
  // of some playbacks came right when the display takes the frames of the
  // vsync, 3 to 7 frames a second dropped until the next seek (djnice/
  // cinefuze#260). On: Snap picks a vsync far enough for every frame.
  void SetShortLead(bool on)
  {
    std::lock_guard<std::mutex> lk(m_snapLock);
    m_shortLead = on;
  }

  int64_t Snap(int64_t desired)
  {
    const int64_t last = m_last, period = m_period;
    int64_t lead;
    {
      // test statistics: how far ahead the player releases its frames
      timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const int64_t margin = desired - (int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec);
      lead = margin;
      m_snapN++;
      m_snapSum += margin;
      if (margin < 0)
        m_snapLate++;
      int64_t mn = m_snapMin;
      while (margin < mn && !m_snapMin.compare_exchange_weak(mn, margin))
        ;
    }
    if (!last || period <= 0)
      return desired;
    std::lock_guard<std::mutex> lk(m_snapLock);
    if (!m_prevD || desired - m_prevD > 500000000 || desired < m_prevD - 500000000)
    {
      // a new playback or a seek
      m_prevV = 0;
      m_chain = PropInt(PROP_SNAP_CHAIN, 1) != 0;
      m_phase = PropInt(PROP_SNAP_PHASE, INT_MIN);
      m_off = m_offPeriod = 0;
      m_leadN = 0;
      m_latch = PropInt(PROP_LATCH, 1) != 0;
      m_stats = PropInt(PROP_VSYNC, 0) == 1;
      m_d = {};
      m_cbN = 0;
      m_cbDMin = INT64_MAX;
      m_cbDMax = m_cbLateMax = 0;
      if (m_stats || m_phase != INT_MIN || !m_chain)
        LOGI("vsync snapping: chain %d, phase %d us", m_chain, m_phase);
    }
    if (m_phase != INT_MIN)
    {
      // test: the desired times moved to the given phase, from their mean
      // phase over 24 frames (again after a display mode change); 0 is the
      // worst one, the border between two slots
      if (std::llabs(period - m_offPeriod) > period / 100)
      {
        m_offPeriod = period;
        m_phN = 0;
        m_phSin = m_phCos = 0;
      }
      if (m_phN < 24)
      {
        const double a = 2 * M_PI * double(desired - last) / double(period);
        m_phSin += std::sin(a);
        m_phCos += std::cos(a);
        if (++m_phN == 24)
        {
          const double mean = std::atan2(m_phSin, m_phCos) / (2 * M_PI); // vsyncs after `last`
          const double f = 0.5 + m_phase * 1000.0 / double(period) - mean;
          m_off = int64_t((f - std::floor(f)) * double(period));
          LOGI("vsync snapping test: desired times moved %.3f ms", m_off / 1e6);
        }
      }
    }
    desired += m_off;
    // the vsync nearest to the desired time, half a period before it
    const double x = double(desired + LatchShift(lead, period) - last) / double(period);
    int64_t k = int64_t(std::floor(x + 0.5));
    if (m_chain && m_prevV && desired > m_prevD && desired - m_prevD < 4 * period)
    {
      // Near the middle between two vsyncs the jitter of the desired times
      // (1 ms container timestamps, the player's clock) picked one or the
      // other vsync frame by frame: two frames in one vsync (one of them
      // dropped) and none in the next, for the whole playback when its
      // phase to the display stayed there. There the frame's vsync follows
      // the previous frame's by the desired times' distance.
      const int64_t n = std::llround(double(desired - m_prevD) / double(period));
      if (std::fabs(x - std::floor(x) - 0.5) < SNAP_CHAIN_ZONE && n >= 1)
      {
        const int64_t lo = int64_t(std::floor(x));
        const int64_t kc = int64_t(std::floor(double(m_prevV + n * period - last) / double(period) + 0.5));
        if (kc == lo || kc == lo + 1)
          k = kc;
      }
    }
    const int64_t vsync = last + k * period;
    m_prevV = vsync;
    m_prevD = desired;
    const int64_t snapped = vsync - period / 2;
    if (m_stats)
      Stats(desired, snapped, last, period);
    return snapped;
  }

  int64_t Period() const { return m_period; }

  // release statistics since the last call: frames, late ones, avg/min ms ahead
  std::string TakeStats()
  {
    const int64_t n = m_snapN.exchange(0), late = m_snapLate.exchange(0), sum = m_snapSum.exchange(0),
                  mn = m_snapMin.exchange(INT64_MAX);
    char b[128];
    snprintf(b, sizeof(b), "%lld released, %lld late, ahead avg %.1f min %.1f ms", (long long)n,
             (long long)late, n ? sum / 1e6 / n : 0.0, n ? mn / 1e6 : 0.0);
    return b;
  }

private:
  // How much later than the desired time the vsync is looked for, so that the
  // nearest one is never closer than its latch and the margin (SetShortLead):
  // the vsync is at most half a period before the time looked for, its latch
  // one period before the vsync. From the median of the player's last leads
  // (constant in a playback but for frames that came late); a step of it
  // moves the frames by a vsync once, so only when it really changed. 0 with
  // a lead long enough: every other player path. Under m_snapLock.
  int64_t LatchShift(int64_t lead, int64_t period)
  {
    if (!m_shortLead || !m_latch)
      return 0;
    if (lead > 0 && lead < 500000000)
      m_leads[m_leadN++ % LEADS] = lead;
    if (m_leadN >= LEADS)
    {
      int64_t l[LEADS];
      std::copy(m_leads, m_leads + LEADS, l);
      std::nth_element(l, l + LEADS / 2, l + LEADS);
      if (std::llabs(l[LEADS / 2] - m_lead) > 5000000)
      {
        LOGI("vsync snapping: the frames come %.1f ms ahead (%.1f before)", l[LEADS / 2] / 1e6, m_lead / 1e6);
        m_lead = l[LEADS / 2];
      }
    }
    return std::max<int64_t>(0, period * 3 / 2 + LATCH_MARGIN_NS - m_lead);
  }

  static constexpr int LEADS = 15;
  bool m_shortLead = false, m_latch = true;
  int64_t m_leads[LEADS] = {}, m_lead = LATCH_LEAD_NS;
  int m_leadN = 0;

  typedef void (*FrameCb64)(int64_t, void*);
  struct AChoreographer;
  AChoreographer* (*m_getInstance)() = nullptr;
  void (*m_post64)(AChoreographer*, FrameCb64, void*) = nullptr;
  AChoreographer* m_chor = nullptr;
  std::atomic<int64_t> m_last{0};
  std::atomic<int64_t> m_period{0};
  std::atomic<int64_t> m_snapN{0}, m_snapLate{0}, m_snapSum{0}, m_snapMin{INT64_MAX};
  int64_t m_deltas[32] = {};
  int m_nDeltas = 0;
  // the previous release (Snap): its desired time and vsync; the switches
  // (read at a playback's start or a seek)
  std::mutex m_snapLock;
  int64_t m_prevD = 0, m_prevV = 0, m_off = 0, m_offPeriod = 0;
  int m_phase = INT_MIN, m_phN = 0;
  double m_phSin = 0, m_phCos = 0;
  bool m_chain = true, m_stats = false;

  // debug.dvfp.vsync: snapping statistics every second (Choreographer side
  // written by the tracker thread, release side under m_snapLock)
  std::atomic<int64_t> m_cbN{0}, m_cbDMin{INT64_MAX}, m_cbDMax{0}, m_cbLateMax{0};
  struct
  {
    int64_t t0 = 0, n = 0, late = 0, aheadMin = INT64_MAX, aheadSum = 0, shiftMin = INT64_MAX, shiftMax = INT64_MIN;
    int64_t prevSnap = 0, prevDesired = 0, gap[5] = {}, dDesMin = INT64_MAX, dDesMax = INT64_MIN;
    long long omx = -1, rec = -1, pdrop = -1;
  } m_d;

  // the video composer: decoded, received and dropped frames
  static bool ReadComposer(long long& omx, long long& rec, long long& pdrop)
  {
    char b[256] = {};
    const int fd = open("/sys/class/video_composer/drop_cnt", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      return false;
    const ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    return n > 0 && sscanf(b, "rec_cnt: %lld, omx_index: %lld, valid_cnt: %*lld, player_drop_cnt: %lld", &rec, &omx,
                           &pdrop) == 3;
  }

  // one release into the statistics, logged every second
  void Stats(int64_t desired, int64_t snapped, int64_t last, int64_t period)
  {
    const int64_t now = NowNs();
    auto& d = m_d;
    d.n++;
    const int64_t ahead = snapped - now;
    if (ahead < 0)
      d.late++;
    d.aheadMin = std::min(d.aheadMin, ahead);
    d.aheadSum += ahead;
    d.shiftMin = std::min(d.shiftMin, snapped - desired);
    d.shiftMax = std::max(d.shiftMax, snapped - desired);
    if (d.prevSnap)
    {
      // vsync slots from the previous release: 0 = the same vsync (a drop)
      const int64_t g = snapped - d.prevSnap;
      d.gap[g < 0 ? 4 : std::min<int64_t>((g + period / 2) / period, 3)]++;
      const int64_t dd = desired - d.prevDesired;
      d.dDesMin = std::min(d.dDesMin, dd);
      d.dDesMax = std::max(d.dDesMax, dd);
    }
    d.prevSnap = snapped;
    d.prevDesired = desired;
    if (!d.t0)
    {
      d.t0 = now;
      ReadComposer(d.omx, d.rec, d.pdrop);
      return;
    }
    if (now - d.t0 < 1000000000)
      return;
    long long omx = -1, rec = -1, pdrop = -1;
    ReadComposer(omx, rec, pdrop);
    const double s = (now - d.t0) / 1e9;
    const int64_t cbN = m_cbN.exchange(0), cbMin = m_cbDMin.exchange(INT64_MAX), cbMax = m_cbDMax.exchange(0),
                  cbLate = m_cbLateMax.exchange(0);
    // period, phase of the last vsync, its age; Choreographer callbacks and
    // their intervals; releases, late ones, ms ahead of now, snapped - desired,
    // vsyncs from the previous release (0: two frames in one vsync), desired
    // time intervals; the composer's counters per second (norender: decoded
    // but not released for rendering)
    LOGI("vsync P %.3f phase %.3f age %.1f | cb %.1f/s d %.2f..%.2f late<=%.2f | rel %.1f/s late %lld ahead "
         "min %.1f avg %.1f shift %.1f..%.1f slots 0:%lld 1:%lld 2:%lld 3+:%lld back:%lld dDes %.2f..%.2f | dec "
         "%.1f/s norender %.1f/s comp %.1f/s pdrop %.1f/s",
         period / 1e6, double(last % period) / 1e6, (now - last) / 1e6, cbN / s, cbN ? cbMin / 1e6 : 0.0,
         cbMax / 1e6, cbLate / 1e6, d.n / s, (long long)d.late, d.aheadMin / 1e6, d.aheadSum / 1e6 / d.n,
         d.shiftMin / 1e6, d.shiftMax / 1e6, (long long)d.gap[0], (long long)d.gap[1], (long long)d.gap[2],
         (long long)d.gap[3], (long long)d.gap[4], d.dDesMin == INT64_MAX ? 0.0 : d.dDesMin / 1e6,
         d.dDesMax == INT64_MIN ? 0.0 : d.dDesMax / 1e6, (omx - d.omx) / s, (omx - d.omx - d.n) / s,
         (rec - d.rec) / s, (pdrop - d.pdrop) / s);
    const int64_t ps = d.prevSnap, pd = d.prevDesired;
    d = {};
    d.prevSnap = ps;
    d.prevDesired = pd;
    d.t0 = now;
    d.omx = omx;
    d.rec = rec;
    d.pdrop = pdrop;
  }

  VsyncTracker() { std::thread(&VsyncTracker::Run, this).detach(); }

  void Run()
  {
    pthread_setname_np(pthread_self(), "dvfp-vsync");
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (lib)
    {
      m_getInstance = reinterpret_cast<decltype(m_getInstance)>(dlsym(lib, "AChoreographer_getInstance"));
      m_post64 = reinterpret_cast<decltype(m_post64)>(dlsym(lib, "AChoreographer_postFrameCallback64"));
    }
    ALooper* looper = ALooper_prepare(0);
    if (!looper || !m_getInstance || !m_post64 || !(m_chor = m_getInstance()))
    {
      LOGW("no AChoreographer (API 29+): render times are not aligned to the vsync");
      return;
    }
    m_post64(m_chor, &VsyncTracker::OnFrame, this);
    while (true)
      ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
  }

  static void OnFrame(int64_t frameTimeNanos, void* data)
  {
    auto* t = static_cast<VsyncTracker*>(data);
    const int64_t last = t->m_last;
    {
      // statistics (debug.dvfp.vsync): the callbacks and their intervals
      t->m_cbN++;
      const int64_t late = NowNs() - frameTimeNanos;
      if (late > t->m_cbLateMax)
        t->m_cbLateMax = late;
      if (last)
      {
        const int64_t d = frameTimeNanos - last;
        if (d < t->m_cbDMin)
          t->m_cbDMin = d;
        if (d > t->m_cbDMax)
          t->m_cbDMax = d;
      }
    }
    if (last)
    {
      // the period: median of the recent intervals (a skipped vsync is an
      // outlier; after a display mode change, e.g. the Dune AFR switching
      // to 24 Hz behind Android's back, the new period wins in 16 vsyncs)
      const int64_t d = frameTimeNanos - last;
      const int64_t p = t->m_period;
      if (d > 4000000 && d < 100000000)
      {
        t->m_deltas[t->m_nDeltas++ % 32] = d;
        const int n = std::min(t->m_nDeltas, 32);
        if (n >= 8)
        {
          int64_t s[32];
          std::copy(t->m_deltas, t->m_deltas + n, s);
          std::nth_element(s, s + n / 2, s + n);
          const int64_t np = s[n / 2];
          if (p <= 0 || std::llabs(np - p) > 100000)
            LOGI("display vsync period %.3f ms", np / 1e6);
          t->m_period = np;
        }
      }
    }
    t->m_last = frameTimeNanos;
    t->m_post64(t->m_chor, &VsyncTracker::OnFrame, t);
  }
};
} // namespace

// ---------------------------------------------------------------------------

struct dvfp
{
  ~dvfp() { Stop(); }

  bool Start(int width, int height);
  void Stop();

  int Filter(const uint8_t* in, size_t size, const uint8_t** out, size_t* outSize);
  int FilterHdr10Plus(const uint8_t* in, size_t size, const uint8_t** out, size_t* outSize);
  void LogHdr10Plus() const
  {
    LOGI("HDR10+ to profile 8.1: %llu RPUs, %llu level changes, %llu repeated without metadata",
         (unsigned long long)m_h10Rpus, (unsigned long long)m_h10Changes, (unsigned long long)m_rpuRepeated);
  }
  void Commit(int64_t pts);
  void Drop();
  void Flush();
  void GetStats(dvfp_stats& s) const;
  int64_t LeadNs() const;
  void SetDemo(int on) { m_demo = on ? 1 : 0; }
  bool RestartOnFlush() const { return m_started && m_zidoo; }

  int mode{DVFP_MODE_CONVERT};

private:
  struct ElPacket
  {
    int64_t pts;
    std::vector<uint8_t> data; // Annex-B
    std::shared_ptr<felgpu_meta> meta; // the RPU travels with the EL picture
    bool flush;
    bool gap{false}; // the access unit of pts carried no EL
  };
  struct ElFrame
  {
    int buf{-1}; // EL pool buffer
    std::shared_ptr<felgpu_meta> meta;
  };

  bool StartElDecoder();
  void ElThread();
  void GpuThread(std::promise<bool> ready);
  // SC2: hands an EL picture (the image of pts) to the kernel, which keeps it
  // until the display is done with it; false: the image is deleted
  bool Sc2Queue(AImage* image, int64_t pts);
  // SC2: deletes the images the display is done with (DVFEL_IOC_SC2_WAIT_DONE)
  void Sc2DoneThread();
  // SC2: deletes all images (after the session ended)
  void Sc2ReleaseAll();
  // Zidoo (aml_dvfel): registers the buffers, arms the session for the next
  // V4L2 decoder and composes its frames; the kernel decodes the EL and shows
  // the composed frames
  void ZidooGpuThread(std::promise<bool> ready);
  // Zidoo: the EL access units to the kernel (EL_CONTROL) in decode order
  void ZidooElThread();
  // Zidoo: a new session for the next decoder start (a seek: the kernel ends
  // the session when its decoder is flushed); false if it could not be armed
  bool ZidooRearm();
  // takes the EL frame of pts out of m_elFrames; release with ReleaseElFrame
  bool WaitForFrame(int64_t pts, ElFrame& el);
  void ReleaseElFrame(ElFrame& el); // m_lock held
  // the packet pts of a frame by the CRC of its RPU; -1 if not known
  int64_t PtsForRpuCrc(uint32_t crc);
  // the mapping of a frame decoded before the last flush, by its RPU CRC
  bool StaleMeta(uint32_t crc, std::shared_ptr<felgpu_meta>& meta);

  int m_width{0};
  int m_height{0};
  int m_elWidth{0};
  int m_elHeight{0};
  int m_elPoolFd[EL_POOL];
  bool m_elPoolBusy[EL_POOL]{};
  bool m_started{false};
  // SC2: composition by the Dolby Vision core (FEL mode on an S905X4)
  bool m_sc2{false};
  std::set<uint32_t> m_sc2Ids;             // EL pictures the kernel holds (ids), m_lock
  std::atomic<int> m_sc2Held{0};           // their number
  int m_sc2MaxImages{SC2_EL_IMAGES};       // the reader's images
  int m_sc2Buffers{SC2_EL_BUFFERS};        // pictures in the decoder + with the kernel
  std::thread m_sc2DoneThread;
  uint64_t m_sc2QueueErrors{0};
  // SC2 diagnostics (Sc2DoneThread logs them every 5 s)
  std::atomic<uint64_t> m_sc2Queued{0}, m_sc2QueueFailed{0}, m_sc2Done{0};
  std::atomic<int64_t> m_sc2LastOutNs{0};
  std::atomic<int> m_sc2MaxGapMs{0};
  // Zidoo: the session (/dev/dvfel of the GPU thread, the owner file: the EL
  // thread uses it too) and its generation
  bool m_zidoo{false};
  bool m_zUsePts{false}; // the usepts setting held for this session (ZidooUsePtsRelease at Stop)
  std::atomic<int> m_zDev{-1};
  std::atomic<uint32_t> m_zGen{0};
  std::atomic<bool> m_zFatal{false};
  std::mutex m_zSessLock;     // the session ioctls (DISARM, REG_BUFS, ARM)
  dvfel_reg_bufs m_zReg{};    // the registered buffers, for a re-arm
  uint32_t m_zArmFlags{0};
  std::atomic<uint32_t> m_zSessions{0}; // sessions armed (the EL thread restarts at a new one)
  std::atomic<uint32_t> m_zEpoch{0};    // flushes (m_lock): EL packets of an older one are dropped
  std::map<int64_t, int64_t> m_zCommitNs; // pts -> when its access unit was committed (m_lock)
  std::atomic<uint64_t> m_zRearms{0}, m_zRearmFailed{0};
  std::atomic<uint64_t> m_zElAus{0}, m_zElNoEl{0}, m_zElErrors{0}, m_zResyncs{0};
  std::atomic<uint64_t> m_zBeginErrors{0}, m_zDoneErrors{0}, m_zElMissing{0};
  std::atomic<bool> m_stop{false};
  std::atomic<int> m_leadUs{0}; // the kernel holds the frames back by this (DVFEL_IOC_SET_LEAD)
  std::atomic<int> m_demo{0};   // dvfp_set_demo (debug.dvfp.demo 1 turns it on too)

  // the EL decoder, set up by Start
  NdkImageApi m_api{};
  AImageReader* m_reader{nullptr};
  AMediaCodec* m_elCodec{nullptr};
  int m_elDev{-1};

  // the filtered access unit and what belongs to it until commit/drop
  std::vector<uint8_t> m_out;
  std::vector<uint8_t> m_pendingRpu;
  std::vector<uint8_t> m_pendingEl;
  bool m_pendingCrcValid{false};
  uint32_t m_pendingCrc{0};
  std::shared_ptr<felgpu_meta> m_lastMeta;
  int m_convertErrors{0};
  // the last RPU (original, as sent to the decoder, its CRC): pictures
  // without one get it again
  std::vector<uint8_t> m_lastRpuIn;
  std::vector<uint8_t> m_lastRpuOut;
  // DVFP_MODE_HDR10PLUS: the stream's static HDR metadata, the values of the
  // last generated RPU
  hdr10plus::Static m_h10Static;
  hdr10plus::Values m_h10Last{};
  bool m_h10Have{false};
  uint64_t m_h10Rpus{0}, m_h10Changes{0};
  int m_h10Dbg{0};
  bool m_h10Opts{false};
  bool m_lastCrcValid{false};
  uint32_t m_lastCrc{0};
  bool m_elSeen{false}; // an access unit with EL was committed

  mutable std::mutex m_lock;
  std::condition_variable m_elCond;    // EL input queue
  std::condition_variable m_readyCond; // new EL frame
  std::deque<ElPacket> m_elQueue;
  std::map<int64_t, ElFrame> m_elFrames; // by display pts
  std::map<int64_t, uint32_t> m_crcByPts; // RPU CRC of the packets given to the decoder
  int m_deepMatchLogged{0}; // (PtsForRpuCrc: matches past CRC_SEARCH logged)
  int m_missRun{0}; // (PtsForRpuCrc: frames in a row that matched no packet)
  std::map<int64_t, std::shared_ptr<felgpu_meta>> m_metaByPts; // RPU mapping by packet pts
  // the RPU mappings by CRC of the packets not shown before the last flush:
  // frames decoded before it may still reach the display (the decoder's
  // output queue), they get their mapping without the residual
  std::map<uint32_t, std::shared_ptr<felgpu_meta>> m_staleMeta;
  int64_t m_lastJobPts{INT64_MIN}; // last frame the kernel asked for
  // frames shown before the first decodable EL picture after a start or seek
  // (skipped leading pictures) get no EL: no waiting for them
  int64_t m_noElBefore{INT64_MIN};
  // frames whose EL is missing or not decodable (an access unit without EL,
  // the pictures after it until the next EL IRAP): no waiting for them
  std::set<int64_t> m_noElPts;
  int m_noPairLogged{0}; // since start or the last flush
  int m_noCrcLogged{0};

  std::thread m_elThread;
  std::thread m_gpuThread;

  // statistics
  std::atomic<uint64_t> m_composed{0};
  std::atomic<uint64_t> m_passthrough{0};
  std::atomic<uint64_t> m_elDecoded{0};
  std::atomic<uint64_t> m_noElSkipped{0}; // passed through without waiting
  std::atomic<uint64_t> m_mappedOnly{0};  // without EL, composed with the mapping only
  std::atomic<uint64_t> m_noCrc{0};
  std::atomic<uint64_t> m_stale{0}; // decoded before a flush, shown after it
  uint64_t m_rpuRepeated{0};        // access units without an RPU (filter)
  std::atomic<uint64_t> m_elGaps{0}; // access units without EL in a stream with EL
  // hardware EL decoder: pictures in and out, pts of the last output
  std::atomic<uint64_t> m_elInputs{0};
  std::atomic<uint64_t> m_elOutputs{0};
  std::atomic<int64_t> m_elLastOut{0};
  std::atomic<int> m_elInFlight{0}; // pictures in the EL decoder that will come out
  std::atomic<uint64_t> m_elOverflow{0}; // outputs dropped with the pool full
  double m_gpuMsSum{0};                  // GPU thread
  float m_gpuMsMax{0};
  std::vector<float> m_gpuMs; // per composed frame, GPU thread until Stop
};

// ---------------------------------------------------------------------------
// filter

int dvfp::Filter(const uint8_t* in, size_t size, const uint8_t** out, size_t* outSize)
{
  if (mode == DVFP_MODE_HDR10PLUS)
    return FilterHdr10Plus(in, size, out, outSize);
  // what an earlier access unit left uncommitted belongs to no packet
  Drop();
  m_out.clear();
  m_out.reserve(size + 64 + m_lastRpuOut.size());
  bool ok = true;
  bool vcl = false, hasRpu = false;
  // where the end of sequence / end of bitstream NAL units at the end begin
  size_t tail = SIZE_MAX;

  ForEachNal(in, size, [&](const uint8_t* nal, size_t n) {
    const int type = n >= 2 ? NalType(nal) : -1;
    if (type == 36 || type == 37)
    {
      if (tail == SIZE_MAX)
        tail = m_out.size();
    }
    else if (type != 63)
    {
      tail = SIZE_MAX;
    }
    if (type >= 0 && type < 32)
      vcl = true;
    if (type == 63)
    {
      // a NAL 63 carries an EL NAL unit behind its own 2-byte header; it never
      // goes to the base layer decoder
      if (mode == DVFP_MODE_FEL && n > 4)
      {
        m_pendingEl.insert(m_pendingEl.end(), START_CODE, START_CODE + 4);
        m_pendingEl.insert(m_pendingEl.end(), nal + 2, nal + n);
      }
      return;
    }
    if (type == 62)
    {
      // the original RPU, before the conversion
      m_pendingRpu.assign(nal, nal + n);
      const uint8_t* sent = nal;
      size_t sentSize = n;
      const DoviData* converted = nullptr;
      DoviRpuOpaque* rpu = dovi_parse_unspec62_nalu(nal, n);
      const DoviRpuDataHeader* hdr = rpu ? dovi_rpu_get_header(rpu) : nullptr;
      // SC2: the Dolby Vision core composes with the original profile 7 RPU
      if (hdr && hdr->guessed_profile == 7 && !m_sc2)
      {
        // profile 8.1 with a no-op mapping (libdovi mode 2)
        if (dovi_convert_rpu_with_mode(rpu, 2) >= 0)
          converted = dovi_write_unspec62_nalu(rpu);
        if (converted && converted->data && converted->len)
        {
          sent = converted->data;
          sentSize = converted->len;
        }
        else
        {
          ok = false;
        }
      }
      else if (!hdr)
      {
        ok = false;
      }
      if (hdr)
        dovi_rpu_free_header(hdr);
      if (rpu)
        dovi_rpu_free(rpu);
      m_out.insert(m_out.end(), START_CODE, START_CODE + 4);
      m_out.insert(m_out.end(), sent, sent + sentSize);
      m_pendingCrcValid = RpuTailCrc(sent, sentSize, m_pendingCrc);
      hasRpu = true;
      m_lastRpuIn = m_pendingRpu;
      m_lastRpuOut.assign(sent, sent + sentSize);
      m_lastCrcValid = m_pendingCrcValid;
      m_lastCrc = m_pendingCrc;
      if (converted)
        dovi_data_free(converted);
      return;
    }
    m_out.insert(m_out.end(), START_CODE, START_CODE + 4);
    m_out.insert(m_out.end(), nal, nal + n);
  });

  // a picture without an RPU (seen in files muxed from a dual layer source
  // whose EL had another picture order: about half the access units without
  // RPU and EL) would go to the display as the base layer as it is, a flash
  // between the composed frames; it gets the last RPU instead, after its
  // slices, as the decoder of a Dolby Vision display keeps the last metadata
  if (vcl && !hasRpu && !m_lastRpuOut.empty())
  {
    const size_t at = tail == SIZE_MAX ? m_out.size() : tail;
    m_out.insert(m_out.begin() + at, m_lastRpuOut.begin(), m_lastRpuOut.end());
    m_out.insert(m_out.begin() + at, START_CODE, START_CODE + 4);
    m_pendingRpu = m_lastRpuIn;
    m_pendingCrcValid = m_lastCrcValid;
    m_pendingCrc = m_lastCrc;
    if (m_rpuRepeated++ < 5)
      LOGI("access unit without an RPU: the last one repeated");
  }

  *out = m_out.data();
  *outSize = m_out.size();
  // the RPU goes as it is then; the EL is removed all the same
  if (!ok && m_convertErrors++ < 10)
    LOGW("RPU not converted to profile 8.1, passed unchanged");
  return 0;
}

// HDR10+ -> profile 8.1: the access unit as it is (its HDR10+ SEI too), the
// RPU generated from its HDR10+ metadata after its slices; a picture without
// HDR10+ metadata gets the last RPU (a Dolby Vision display needs one with
// every frame; some encodes drop the SEIs for the end credits)
int dvfp::FilterHdr10Plus(const uint8_t* in, size_t size, const uint8_t** out, size_t* outSize)
{
  Drop();
  m_out.clear();
  m_out.reserve(size + 64 + m_lastRpuOut.size());
  bool vcl = false, hasRpu = false, haveMeta = false;
  hdr10plus::Meta meta;
  size_t tail = SIZE_MAX;
  std::string types; // debug.dvfp.h10dbg: the NAL units of access units without HDR10+ metadata
  const bool dbg = m_h10Dbg < 100 && PropInt("debug.dvfp.h10dbg", 0) > 0;
  ForEachNal(in, size, [&](const uint8_t* nal, size_t n) {
    const int type = n >= 2 ? NalType(nal) : -1;
    if (dbg && type == 39 && !m_h10Opts)
    {
      // the encoder's options (x265's user data unregistered SEI)
      const char* p = static_cast<const char*>(memmem(nal, n, "hdr10", 5));
      if (p)
      {
        m_h10Opts = true;
        const size_t at = p - reinterpret_cast<const char*>(nal);
        const size_t from = at > 60 ? at - 60 : 0;
        LOGI("h10dbg encoder: %.*s", int(std::min<size_t>(200, n - from)), reinterpret_cast<const char*>(nal) + from);
      }
    }
    if (dbg)
    {
      char b[48];
      if (type == 39 && n > 4)
        snprintf(b, sizeof(b), "%d(%zu:%02x%02x%02x) ", type, n, nal[2], nal[3], nal[4]);
      else
        snprintf(b, sizeof(b), "%d(%zu) ", type, n);
      types += b;
    }
    if (type == 36 || type == 37)
    {
      if (tail == SIZE_MAX)
        tail = m_out.size();
    }
    else
    {
      tail = SIZE_MAX;
    }
    if (type >= 0 && type < 32)
      vcl = true;
    else if (type == 39 && hdr10plus::ParseSei(nal, n, m_h10Static, meta))
      haveMeta = true;
    else if (type == 62)
      hasRpu = true; // a stream with its own RPU keeps it
    m_out.insert(m_out.end(), START_CODE, START_CODE + 4);
    m_out.insert(m_out.end(), nal, nal + n);
  });

  if (vcl && !hasRpu)
  {
    if (haveMeta)
    {
      const hdr10plus::Values v = hdr10plus::Convert(meta, m_h10Static);
      if (!m_h10Have || v != m_h10Last)
      {
        if (m_h10Changes++ < 3 || !m_h10Have)
          LOGI("HDR10+ -> RPU: source %u..%u, L1 %u / %u / %u, L6 %u / %u / %u / %u", v.sourceMinPq,
               v.sourceMaxPq, v.minPq, v.maxPq, v.avgPq, v.mdlMax, v.mdlMin, v.maxCll, v.maxFall);
        m_lastRpuOut = hdr10plus::WriteRpu(v);
        m_h10Last = v;
        m_h10Have = true;
      }
    }
    if (!m_lastRpuOut.empty())
    {
      const size_t at = tail == SIZE_MAX ? m_out.size() : tail;
      m_out.insert(m_out.begin() + at, m_lastRpuOut.begin(), m_lastRpuOut.end());
      m_out.insert(m_out.begin() + at, START_CODE, START_CODE + 4);
      m_h10Rpus++;
      if (!haveMeta && m_rpuRepeated++ < 5)
        LOGI("access unit without HDR10+ metadata: the last RPU repeated");
    }
    if (dbg && haveMeta)
    {
      m_h10Dbg++;
      LOGI("h10dbg AU %llu meta L1 %u/%u/%u: %s", (unsigned long long)m_h10Rpus, m_h10Last.minPq, m_h10Last.maxPq,
           m_h10Last.avgPq, types.c_str());
    }
  }
  *out = m_out.data();
  *outSize = m_out.size();
  return 0;
}

void dvfp::Drop()
{
  m_pendingRpu.clear();
  m_pendingEl.clear();
  m_pendingCrcValid = false;
}

void dvfp::Commit(int64_t pts)
{
  if (!m_started || pts < 0)
  {
    Drop();
    return;
  }

  std::shared_ptr<felgpu_meta> meta;
  if (!m_pendingRpu.empty())
    meta = ParseRpu(m_pendingRpu.data(), m_pendingRpu.size(), m_lastMeta);
  if (meta)
    m_lastMeta = meta;

  if (m_sc2 && m_pendingCrcValid)
  {
    // the kernel names the frames the display shows by these
    dvfel_sc2_hint hint{};
    hint.pts_us = pts;
    hint.rpu_crc = m_pendingCrc;
    ioctl(m_elDev, DVFEL_IOC_SC2_BL_HINT, &hint);
  }
  std::lock_guard<std::mutex> lock(m_lock);
  if (m_pendingCrcValid)
  {
    m_crcByPts[pts] = m_pendingCrc;
    while (m_crcByPts.size() > MAX_CRC)
      m_crcByPts.erase(m_crcByPts.begin());
  }
  if (meta)
  {
    // for frames that get no EL (composed with the mapping only)
    m_metaByPts[pts] = meta;
    while (m_metaByPts.size() > MAX_META)
      m_metaByPts.erase(m_metaByPts.begin());
  }
  if (m_zidoo)
  {
    // when the access unit came (the cadence statistics: the input's lead)
    m_zCommitNs[pts] = NowNs();
    while (m_zCommitNs.size() > MAX_META)
      m_zCommitNs.erase(m_zCommitNs.begin());
  }
  if (!m_pendingEl.empty() && m_elQueue.size() < MAX_EL_QUEUE)
  {
    // the RPU closes the EL access unit as in a demuxed EL stream: without a
    // NAL unit after the last slice, the Amlogic HEVC decoder's back end times
    // out (200 ms) on some pictures, and the pictures referencing them are lost
    if (!m_pendingRpu.empty())
    {
      m_pendingEl.insert(m_pendingEl.end(), START_CODE, START_CODE + 4);
      m_pendingEl.insert(m_pendingEl.end(), m_pendingRpu.begin(), m_pendingRpu.end());
    }
    m_elQueue.push_back({pts, std::move(m_pendingEl), meta, false});
    m_elSeen = true;
    m_elCond.notify_all();
  }
  else if ((m_elSeen || !m_pendingEl.empty()) && m_elQueue.size() < 2 * MAX_EL_QUEUE)
  {
    // an access unit without EL (or no room for it): the EL pictures after it
    // may reference its picture, the EL decoder waits for its next IRAP
    m_elQueue.push_back({pts, {}, nullptr, false, true});
    m_elGaps++;
    m_elCond.notify_all();
  }
  m_pendingEl.clear();
  m_pendingRpu.clear();
  m_pendingCrcValid = false;
}

void dvfp::Flush()
{
  // the access unit filtered last stays: it may be queued after the flush
  // (VLC restarts its decoder between the filter and the queueing)
  if (!m_started)
    return;
#if DVFP_ZIDOO
  if (m_zidoo)
  {
    // the kernel ended the session with the decoder's flush: a new one for
    // the decoder the player starts next (it binds at its configuration).
    // The EL access units before the flush never go to it (the epoch)
    std::lock_guard<std::mutex> sess(m_zSessLock);
    {
      std::lock_guard<std::mutex> lock(m_lock);
      m_zEpoch++;
      m_elQueue.clear();
      m_elQueue.push_back({0, {}, nullptr, true});
      m_metaByPts.clear();
      m_crcByPts.clear();
      m_zCommitNs.clear();
      m_noCrcLogged = 0;
      m_elCond.notify_all();
    }
    if (!ZidooRearm())
      LOGW("no new FEL session after the flush: the base layer only from here");
    return;
  }
#endif
  if (m_sc2)
  {
    // the frames before the seek are not shown any more (or without EL)
    uint32_t what = DVFEL_SC2_FLUSH_EL | DVFEL_SC2_FLUSH_HINTS;
    ioctl(m_elDev, DVFEL_IOC_SC2_FLUSH, &what);
  }
  std::lock_guard<std::mutex> lock(m_lock);
  m_elQueue.clear();
  m_elQueue.push_back({0, {}, nullptr, true});
  m_staleMeta.clear();
  for (const auto& c : m_crcByPts)
  {
    auto m = m_metaByPts.find(c.first);
    if (m != m_metaByPts.end() && m->second)
      m_staleMeta[c.second] = m->second;
  }
  m_crcByPts.clear();
  m_missRun = 0;
  m_metaByPts.clear();
  m_noElPts.clear();
  m_lastJobPts = INT64_MIN;
  m_noPairLogged = 0;
  m_noCrcLogged = 0;
  m_elCond.notify_all();
}

int64_t dvfp::PtsForRpuCrc(uint32_t crc)
{
  std::lock_guard<std::mutex> lock(m_lock);
  // frames come in display order, the map is in pts order: the frame is
  // normally the first pending packet; earlier ones it skips were dropped
  size_t n = 0;
  auto it = m_crcByPts.begin();
  for (; it != m_crcByPts.end() && n < CRC_SEARCH; ++it, n++)
  {
    if (it->second != crc)
      continue;
    const int64_t pts = it->first;
    m_crcByPts.erase(m_crcByPts.begin(), std::next(it));
    m_missRun = 0;
    return pts;
  }
  // (a single miss: a frame whose packet was dropped - a deeper packet of
  // the same RPU, a still scene's, must not take the ones before it)
  if (++m_missRun < 3)
    return -1;
  // none of the first ones: more packets than CRC_SEARCH ahead of the frame
  // were never shown - a seek's preroll (the pictures before the target
  // decoded, not displayed) of a UHD disc image resumed mid-film. Nothing was
  // erased on a miss, so every later frame missed too, to the end (FEL lost,
  // djnice/cinefuze#151): the rest searched, the packets before the match
  // dropped
  for (; it != m_crcByPts.end(); ++it, n++)
  {
    if (it->second != crc)
      continue;
    const int64_t pts = it->first;
    m_crcByPts.erase(m_crcByPts.begin(), std::next(it));
    m_missRun = 0;
    if (m_deepMatchLogged < 5)
    {
      m_deepMatchLogged++;
      LOGI("frame matched the packet %zu deep (pts %lld us): the %zu before it never shown, dropped", n,
           (long long)pts, n);
    }
    return pts;
  }
  return -1;
}

bool dvfp::StaleMeta(uint32_t crc, std::shared_ptr<felgpu_meta>& meta)
{
  std::lock_guard<std::mutex> lock(m_lock);
  auto it = m_staleMeta.find(crc);
  if (it == m_staleMeta.end())
    return false;
  meta = it->second;
  return true;
}

// ---------------------------------------------------------------------------
// start / stop

bool dvfp::Start(int width, int height)
{
  if (m_started)
    return true;
  if (width <= 0 || height <= 0 || (width & 3) || (height & 3))
    return false;

  m_width = width;
  m_height = height;
  m_elWidth = width / 2;
  m_elHeight = height / 2;
  for (int i = 0; i < EL_POOL; i++)
  {
    m_elPoolFd[i] = -1;
    m_elPoolBusy[i] = false;
  }
  m_stop = false;
  m_noElBefore = INT64_MIN;
  m_noPairLogged = 0;
  m_noCrcLogged = 0;

  if (IsSc2())
  {
    // the Dolby Vision core composes: the EL decoder only, its pictures to the kernel
    m_sc2 = true;
    m_sc2Held = 0;
    m_sc2MaxImages = std::clamp(PropInt(PROP_SC2_IMAGES, SC2_EL_IMAGES), 3, 16);
    m_sc2Buffers = std::clamp(PropInt(PROP_SC2_BUFFERS, SC2_EL_BUFFERS), 4, 16);
    if (!StartElDecoder())
    {
      m_sc2 = false;
      return false;
    }
    if (ioctl(m_elDev, DVFEL_IOC_SC2_START) < 0)
    {
      LOGE("DVFEL_IOC_SC2_START failed: %s", strerror(errno));
      AMediaCodec_stop(m_elCodec);
      AMediaCodec_delete(m_elCodec);
      AImageReader_delete(m_reader);
      close(m_elDev);
      m_elCodec = nullptr;
      m_reader = nullptr;
      m_elDev = -1;
      m_sc2 = false;
      return false;
    }
    m_elThread = std::thread(&dvfp::ElThread, this);
    m_sc2DoneThread = std::thread(&dvfp::Sc2DoneThread, this);
    m_started = true;
    // the player's sign that a FEL composition runs (removed by Stop); no demo mode here
    const int sfd = open(AppFile("dvfp_fel").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (sfd >= 0)
    {
      const char state[] = "demo=0\nsc2=1\n";
      (void)!write(sfd, state, sizeof(state) - 1);
      close(sfd);
    }
    LOGI("FEL composition by the Dolby Vision core started for %dx%d (SC2)", width, height);
    return true;
  }

  // the menu's switch is for one playback: every file starts with the demo
  // mode as dvfp_set_demo (default: off). Before the GPU thread: it read the
  // last playback's "1" first, the demo mode showed for a second, then went off
  unlink(AppFile("dvfp_demo").c_str());

#if DVFP_ZIDOO
  if (IsZidoo())
  {
    // the kernel decodes the EL and shows the frames: the GPU thread arms the
    // session before this returns, so that the decoder the player starts next
    // binds to it
    if ((width & 31) || width > 3840 || height > 2160)
    {
      LOGE("%dx%d: the Zidoo kernel module needs a width of a multiple of 32 up to 3840x2160", width, height);
      return false;
    }
    // (before the decoder starts: it reads the setting at its start)
    if (!ZidooUsePtsAcquire())
      return false;
    m_zUsePts = true;
    m_zidoo = true;
    m_zGen = 0;
    m_zFatal = false;
    std::promise<bool> zready;
    std::future<bool> zok = zready.get_future();
    m_gpuThread = std::thread(&dvfp::ZidooGpuThread, this, std::move(zready));
    if (!zok.get())
    {
      m_gpuThread.join();
      m_zidoo = false;
      m_zUsePts = false;
      ZidooUsePtsRelease();
      LOGE("Zidoo FEL session failed to start, no FEL composition");
      return false;
    }
    m_elThread = std::thread(&dvfp::ZidooElThread, this);
    m_started = true;
    VsyncTracker::Get().SetShortLead(true);
    const int sfd = open(AppFile("dvfp_fel").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (sfd >= 0)
    {
      const char state[] = "demo=0\n";
      (void)!write(sfd, state, sizeof(state) - 1);
      close(sfd);
    }
    LOGI("FEL composition started for %dx%d (Zidoo aml_dvfel, session %u)", width, height, m_zGen.load());
    return true;
  }
#endif

  std::promise<bool> ready;
  std::future<bool> ok = ready.get_future();
  m_gpuThread = std::thread(&dvfp::GpuThread, this, std::move(ready));
  if (!ok.get())
  {
    m_gpuThread.join();
    for (int i = 0; i < EL_POOL; i++)
    {
      if (m_elPoolFd[i] >= 0)
        close(m_elPoolFd[i]);
      m_elPoolFd[i] = -1;
    }
    LOGE("GPU compositor failed to start, no FEL composition");
    return false;
  }
  if (!StartElDecoder())
  {
    m_stop = true;
    m_gpuThread.join();
    for (int i = 0; i < EL_POOL; i++)
    {
      if (m_elPoolFd[i] >= 0)
        close(m_elPoolFd[i]);
      m_elPoolFd[i] = -1;
    }
    return false;
  }
  m_elThread = std::thread(&dvfp::ElThread, this);
  m_started = true;
  // (unless the GPU thread has written its state already)
  const int sfd = open(AppFile("dvfp_fel").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (sfd >= 0)
  {
    const char state[] = "demo=0\n";
    (void)!write(sfd, state, sizeof(state) - 1);
    close(sfd);
  }
  LOGI("FEL composition started for %dx%d", width, height);
  return true;
}

bool dvfp::StartElDecoder()
{
  m_elDev = open(DVFEL_DEV, O_RDWR | O_CLOEXEC);
  ANativeWindow* window = nullptr;
  const char* elName = "(none of the list)";
  bool ok = m_api.Load() && m_elDev >= 0;
  if (ok)
    ok = m_api.newWithUsage(m_elWidth, m_elHeight, AIMAGE_FORMAT_PRIVATE_, AHB_USAGE_GPU_SAMPLED_IMAGE,
                            m_sc2 ? m_sc2MaxImages : HW_EL_IMAGES, &m_reader) == AMEDIA_OK &&
         AImageReader_getWindow(m_reader, &window) == AMEDIA_OK;
  if (ok)
  {
    for (const char* name : HW_EL_CODECS)
    {
      m_elCodec = AMediaCodec_createCodecByName(name);
      if (m_elCodec)
      {
        elName = name;
        break;
      }
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/hevc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, m_elWidth);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, m_elHeight);
    ok = m_elCodec && AMediaCodec_configure(m_elCodec, fmt, window, nullptr, 0) == AMEDIA_OK &&
         AMediaCodec_start(m_elCodec) == AMEDIA_OK;
    AMediaFormat_delete(fmt);
  }
  if (!ok)
  {
    LOGE("cannot start the hardware EL decoder %s", elName);
    if (m_elCodec)
      AMediaCodec_delete(m_elCodec);
    if (m_reader)
      AImageReader_delete(m_reader);
    if (m_elDev >= 0)
      close(m_elDev);
    m_elCodec = nullptr;
    m_reader = nullptr;
    m_elDev = -1;
    return false;
  }
  LOGI("hardware EL decoder %s started (%dx%d)", elName, m_elWidth, m_elHeight);
  return true;
}

int64_t dvfp::LeadNs() const
{
  // whole vsyncs, as the kernel rounds it
  const int64_t lead = int64_t(m_leadUs) * 1000, period = VsyncTracker::Get().Period();
  if (lead <= 0 || period <= 0)
    return 0;
  return (lead + period / 2) / period * period;
}

void dvfp::Stop()
{
  if (!m_started && !m_gpuThread.joinable())
    return;

  if (m_started)
    unlink(AppFile("dvfp_fel").c_str());
  m_stop = true;
  m_elCond.notify_all();
  m_readyCond.notify_all();
  if (m_elThread.joinable())
    m_elThread.join();
  if (m_gpuThread.joinable())
    m_gpuThread.join();
  if (m_sc2DoneThread.joinable())
    m_sc2DoneThread.join();
  if (m_zidoo)
    VsyncTracker::Get().SetShortLead(false);
  if (m_zUsePts)
  {
    // the firmware's value back (the decoders started after this one read it)
    m_zUsePts = false;
    ZidooUsePtsRelease();
  }
  if (m_sc2)
  {
    // the queued pictures go back; the one on display stays with the kernel
    // (its dma-buf reference) until the driver lets it go
    if (m_elDev >= 0)
      ioctl(m_elDev, DVFEL_IOC_SC2_STOP);
    Sc2ReleaseAll();
  }

  if (m_elCodec)
  {
    AMediaCodec_stop(m_elCodec);
    AMediaCodec_delete(m_elCodec);
    m_elCodec = nullptr;
  }
  if (m_reader)
  {
    AImageReader_delete(m_reader);
    m_reader = nullptr;
  }
  if (m_elDev >= 0)
  {
    close(m_elDev);
    m_elDev = -1;
  }

  if (m_started)
  {
    const uint64_t n = m_composed;
    std::vector<float> t = m_gpuMs;
    std::sort(t.begin(), t.end());
    auto pct = [&t](double p) { return t.empty() ? 0.0f : t[static_cast<size_t>(p * (t.size() - 1))]; };
    const auto slow = std::count_if(t.begin(), t.end(), [](float ms) { return ms > 41.7f; });
    LOGI("stopped, %llu frames composed (gpu avg %.1f ms, median %.1f, p95 %.1f, max %.1f, %ld over "
         "41.7 ms), %llu shown without EL (%llu without waiting, %llu with the mapping only), %llu "
         "EL frames decoded, %llu frames without a matching RPU CRC, %llu from before a flush; "
         "%llu access units without an RPU (the last repeated), %llu without EL",
         (unsigned long long)n, n ? m_gpuMsSum / n : 0.0, pct(0.5), pct(0.95), pct(1.0), (long)slow,
         (unsigned long long)m_passthrough.load(), (unsigned long long)m_noElSkipped.load(),
         (unsigned long long)m_mappedOnly.load(), (unsigned long long)m_elDecoded.load(),
         (unsigned long long)m_noCrc.load(), (unsigned long long)m_stale.load(),
         (unsigned long long)m_rpuRepeated, (unsigned long long)m_elGaps.load());
    if (m_zidoo)
      LOGI("Zidoo session: %llu EL access units to the kernel, %llu declared without EL, %llu EL resyncs, "
           "%llu EL errors; %llu frames without their EL picture; %llu BEGIN and %llu JOB_DONE errors; "
           "%llu new sessions after flushes (%llu failed)%s",
           (unsigned long long)m_zElAus.load(), (unsigned long long)m_zElNoEl.load(),
           (unsigned long long)m_zResyncs.load(), (unsigned long long)m_zElErrors.load(),
           (unsigned long long)m_zElMissing.load(), (unsigned long long)m_zBeginErrors.load(),
           (unsigned long long)m_zDoneErrors.load(), (unsigned long long)m_zRearms.load(),
           (unsigned long long)m_zRearmFailed.load(), m_zFatal ? "; a frame came too late" : "");
  }

  std::lock_guard<std::mutex> lock(m_lock);
  for (auto& f : m_elFrames)
    ReleaseElFrame(f.second);
  m_elFrames.clear();
  m_elQueue.clear();
  m_crcByPts.clear();
  m_metaByPts.clear();
  m_staleMeta.clear();
  m_noElPts.clear();
  // the EL pool, used by both threads
  for (int i = 0; i < EL_POOL; i++)
  {
    if (m_elPoolFd[i] >= 0)
      close(m_elPoolFd[i]);
    m_elPoolFd[i] = -1;
  }
  m_started = false;
  m_zidoo = false;
}

void dvfp::ReleaseElFrame(ElFrame& el)
{
  if (el.buf >= 0 && el.buf < EL_POOL)
  {
    m_elPoolBusy[el.buf] = false;
    m_elCond.notify_all();
  }
  el.buf = -1;
  el.meta.reset();
}

bool dvfp::Sc2Queue(AImage* image, int64_t pts)
{
  uint32_t crc = 0;
  {
    std::lock_guard<std::mutex> lock(m_lock);
    auto c = m_crcByPts.find(pts);
    if (c != m_crcByPts.end())
      crc = c->second;
  }
  AHardwareBuffer* hb = nullptr;
  const NdkImageApi::NativeHandle* h = nullptr;
  if (m_api.getHardwareBuffer(image, &hb) == AMEDIA_OK && hb)
    h = m_api.getNativeHandle(hb);
  dvfel_sc2_el el{};
  el.fence_fd = -1;
  bool queued = false;
  if (h && h->numFds > 0)
  {
    el.fd = h->data[0];
    el.rpu_crc = crc;
    el.pts_us = pts;
    queued = ioctl(m_elDev, DVFEL_IOC_SC2_EL_QUEUE, &el) == 0;
    if (!queued && m_sc2QueueErrors++ < 10)
      LOGE("DVFEL_IOC_SC2_EL_QUEUE failed for %lld us: %s", (long long)pts, strerror(errno));
  }
  else if (m_sc2QueueErrors++ < 10)
  {
    LOGI("EL picture %lld us not queued (no buffer)", (long long)pts);
  }
  // the image goes back at once; the decoder waits on the fence before it
  // decodes into the buffer again (the display shows it until then)
  AImage_deleteAsync(image, queued ? el.fence_fd : -1);
  if (!queued)
  {
    m_sc2QueueFailed++;
    return false;
  }
  m_sc2Queued++;
  std::lock_guard<std::mutex> lock(m_lock);
  m_sc2Ids.insert(el.id);
  m_sc2Held = static_cast<int>(m_sc2Ids.size());
  return true;
}

void dvfp::Sc2DoneThread()
{
  pthread_setname_np(pthread_self(), "dvfp-sc2");
  // diagnostics: a line every 5 s (EL decoder, pictures with the kernel)
  int64_t statsAt = NowNs() + 5000000000LL;
  uint64_t inLast = 0, outLast = 0, queuedLast = 0, doneLast = 0;
  while (!m_stop)
  {
    if (NowNs() >= statsAt)
    {
      statsAt += 5000000000LL;
      const uint64_t in = m_elInputs, out = m_elOutputs, queued = m_sc2Queued, doneN = m_sc2Done;
      LOGI("SC2 5 s: EL in %llu out %llu queued %llu (failed %llu) returned %llu, with the kernel %d, "
           "in the decoder %d, longest output gap %d ms",
           (unsigned long long)(in - inLast), (unsigned long long)(out - outLast),
           (unsigned long long)(queued - queuedLast), (unsigned long long)m_sc2QueueFailed.load(),
           (unsigned long long)(doneN - doneLast), m_sc2Held.load(), m_elInFlight.load(),
           m_sc2MaxGapMs.exchange(0));
      inLast = in;
      outLast = out;
      queuedLast = queued;
      doneLast = doneN;
    }
    dvfel_sc2_done done{};
    done.timeout_ms = 100;
    if (ioctl(m_elDev, DVFEL_IOC_SC2_WAIT_DONE, &done) < 0)
    {
      if (errno != EINTR)
        usleep(10000);
      continue;
    }
    m_sc2Done += done.count;
    std::lock_guard<std::mutex> lock(m_lock);
    for (uint32_t i = 0; i < done.count && i < DVFEL_SC2_MAX_DONE; i++)
      m_sc2Ids.erase(done.id[i]);
    m_sc2Held = static_cast<int>(m_sc2Ids.size());
    if (done.count)
      m_elCond.notify_all();
  }
}

void dvfp::Sc2ReleaseAll()
{
  std::lock_guard<std::mutex> lock(m_lock);
  m_sc2Ids.clear();
  m_sc2Held = 0;
}

void dvfp::GetStats(dvfp_stats& s) const
{
  s = {};
  s.composed = m_composed;
  s.mapped_only = m_mappedOnly;
  s.passthrough = m_passthrough;
  s.no_el_skipped = m_noElSkipped;
  s.el_decoded = m_elDecoded;
  s.el_inputs = m_elInputs;
  s.el_outputs = m_elOutputs;
  s.el_overflow = m_elOverflow;
  s.no_crc_match = m_noCrc;
  s.stale = m_stale;
  std::lock_guard<std::mutex> lock(m_lock); // m_gpuMsSum: GPU thread
  s.gpu_ms_avg = s.composed ? m_gpuMsSum / s.composed : 0.0;
  s.gpu_ms_max = m_gpuMsMax;
}

// ---------------------------------------------------------------------------
// EL decoder thread

void dvfp::ElThread()
{
  pthread_setname_np(pthread_self(), "dvfp-el");
  SetThreadNice("EL");
  AMediaCodec* codec = m_elCodec;
  AImageReader* reader = m_reader;
  const int dev = m_elDev;

  // display order pairing: the EL decoder outputs in display order; the
  // earliest pending packet pts is the output picture's slot. IRAP handling:
  // pictures before the first IRAP after a start or flush are not decodable.
  std::multiset<int64_t> slots;
  std::map<int64_t, std::shared_ptr<felgpu_meta>> metas;
  int skipped = 0;
  bool reordered = false;
  int64_t lastLabel = INT64_MIN;
  bool needIrap = true, skipRasl = false;
  // needIrap because of an access unit without EL (not a start or flush): the
  // frames before the IRAP whose EL pictures were decoded keep them
  bool gapWait = false;
  int gapsLogged = 0;
  // the EL's last parameter sets (VPS / SPS / PPS, Annex B, by type): an EL
  // track may carry them at its start only, and the decoder forgets them at a
  // flush - after a seek it then decoded nothing (every frame fell back to
  // the base layer, late). They go in front of the first IRAP after a flush
  // that does not carry its own.
  std::map<int, std::vector<uint8_t>> params;
  bool resendParams = false;
  int paramsResent = 0;
  uint64_t importErrors = 0, importUs = 0, imports = 0;
  uint64_t staleImages = 0, lateImages = 0;
  int truncated = 0;
  m_elInputs = 0;
  m_elOutputs = 0;
  // the pts of the pictures in the decoder: each needs a pool buffer when it
  // comes out
  std::multiset<int64_t> inFlight;
  m_elInFlight = 0;
  auto outOfDecoder = [&](int64_t label) {
    auto it = inFlight.find(label);
    if (it != inFlight.end())
      inFlight.erase(it);
    // output is in display order: pictures far behind it are lost
    while (!inFlight.empty() && *inFlight.begin() < label - EL_LOST_US)
      inFlight.erase(inFlight.begin());
    m_elInFlight = static_cast<int>(inFlight.size());
  };

  // a free EL pool buffer (m_lock held): frames the display has passed may go
  auto freeBuf = [this]() -> int {
    while (true)
    {
      for (int i = 0; i < EL_POOL; i++)
        if (!m_elPoolBusy[i])
          return i;
      if (m_lastJobPts == INT64_MIN || m_elFrames.empty() ||
          m_elFrames.begin()->first >= m_lastJobPts - PTS_TOLERANCE_US)
        return -1;
      ReleaseElFrame(m_elFrames.begin()->second);
      m_elFrames.erase(m_elFrames.begin());
    }
  };

  // takes the decoded pictures out of the decoder, always: an output the
  // decoder cannot hand over stalls its back end, which times out (200 ms)
  // and marks the picture and everything referencing it as broken until the
  // next IRAP. With the pool full (should not happen with the pacing), the
  // new picture (the farthest ahead) is dropped instead.
  auto drain = [&](int64_t timeoutUs) -> bool {
    while (!m_stop)
    {
      int buf;
      {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_sc2)
        {
          // no pool: the image goes to the kernel and back at once
          buf = 0;
        }
        else
        {
          buf = freeBuf();
          if (buf >= 0)
            m_elPoolBusy[buf] = true;
        }
      }
      auto unbusy = [&] {
        if (buf < 0 || m_sc2)
          return;
        std::lock_guard<std::mutex> lock(m_lock);
        m_elPoolBusy[buf] = false;
      };

      AMediaCodecBufferInfo info;
      const ssize_t o = AMediaCodec_dequeueOutputBuffer(codec, &info, timeoutUs);
      timeoutUs = 0;
      if (o < 0 || (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM))
      {
        if (o >= 0)
          AMediaCodec_releaseOutputBuffer(codec, o, false);
        unbusy();
        if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || o == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
          continue;
        return true;
      }
      AMediaCodec_releaseOutputBuffer(codec, o, buf >= 0);
      m_elOutputs++;
      m_elLastOut = info.presentationTimeUs;
      if (m_sc2)
      {
        // diagnostics: the longest pause between EL outputs (fence waits)
        const int64_t now = NowNs();
        const int64_t last = m_sc2LastOutNs.exchange(now);
        if (last)
          m_sc2MaxGapMs = std::max<int>(m_sc2MaxGapMs, static_cast<int>((now - last) / 1000000));
      }
      outOfDecoder(info.presentationTimeUs);
      if (buf < 0 && m_elOverflow++ < 10)
      {
        std::lock_guard<std::mutex> lock(m_lock);
        LOGI("EL pool full, picture %lld us dropped (EL frames %zu, in the decoder %d, last job %lld)",
             (long long)info.presentationTimeUs, m_elFrames.size(), m_elInFlight.load(),
             (long long)m_lastJobPts);
      }

      // the picture as an image of the reader (its timestamp is the buffer's
      // presentation time): older images arrived late for an earlier output,
      // whose picture is lost; they must not be taken for this one
      AImage* image = nullptr;
      for (int i = 0; buf >= 0 && i < HW_EL_IMAGE_WAIT_MS && !m_stop && !image; i++)
      {
        if (AImageReader_acquireNextImage(reader, &image) != AMEDIA_OK)
        {
          image = nullptr;
          usleep(1000);
          continue;
        }
        int64_t ts = 0;
        AImage_getTimestamp(image, &ts);
        if (ts / 1000 != info.presentationTimeUs)
        {
          if (staleImages++ < 10)
            LOGI("EL image %lld us is not the output %lld us, dropped", (long long)(ts / 1000),
                 (long long)info.presentationTimeUs);
          AImage_delete(image);
          image = nullptr;
        }
      }
      if (buf >= 0 && !image && lateImages++ < 10)
        LOGI("no EL image for output %lld us", (long long)info.presentationTimeUs);
      bool imported = false;
      // SC2: the image itself goes to the kernel once its frame is known
      AImage* keep = nullptr;
      if (image && m_sc2)
      {
        keep = image;
        image = nullptr;
      }
      if (image)
      {
        AHardwareBuffer* hb = nullptr;
        const NdkImageApi::NativeHandle* h = nullptr;
        if (m_api.getHardwareBuffer(image, &hb) == AMEDIA_OK && hb)
          h = m_api.getNativeHandle(hb);
        if (h && h->numFds > 0)
        {
          dvfel_el_import im{};
          im.src_fd = h->data[0];
          im.dst_fd = m_elPoolFd[buf];
          im.width = m_elWidth;
          im.height = m_elHeight;
          imported = ioctl(dev, DVFEL_IOC_EL_IMPORT, &im) == 0;
          if (imported)
          {
            imports++;
            importUs += im.us;
          }
          else if (importErrors++ < 5)
            LOGE("DVFEL_IOC_EL_IMPORT failed: %s", strerror(errno));
        }
        AImage_delete(image);
      }

      // output is in display order: the earliest pending pts is this picture's slot
      for (; skipped > 0 && !slots.empty(); skipped--)
        slots.erase(slots.begin());
      if (slots.empty())
      {
        unbusy();
        if (keep)
          AImage_delete(keep);
        continue;
      }
      const int64_t slot = *slots.begin();
      slots.erase(slots.begin());
      // the pts of the packet that carried the picture
      const int64_t label = info.presentationTimeUs;
      std::unique_lock<std::mutex> lock(m_lock);
      if (!reordered && lastLabel != INT64_MIN && label < lastLabel)
      {
        reordered = true;
        LOGI("the EL picture order differs from the base layer, pairing by display order");
        for (auto it = m_elFrames.lower_bound(slot); it != m_elFrames.end();)
        {
          ReleaseElFrame(it->second);
          it = m_elFrames.erase(it);
        }
      }
      lastLabel = label;
      const int64_t pts = reordered ? slot : label;
      std::shared_ptr<felgpu_meta> meta;
      // the RPU travels with the EL picture
      auto m = metas.find(label);
      if (m != metas.end())
      {
        meta = std::move(m->second);
        metas.erase(m);
      }
      if (m_sc2)
      {
        // the frame of display time pts takes it (by the CRC of its RPU)
        lock.unlock();
        if (keep && Sc2Queue(keep, pts))
          m_elDecoded++;
        continue;
      }
      if (!imported || !meta)
      {
        if (buf >= 0)
          m_elPoolBusy[buf] = false;
        continue;
      }
      auto& entry = m_elFrames[pts];
      ReleaseElFrame(entry);
      entry.buf = buf;
      entry.meta = std::move(meta);
      m_elDecoded++;
      m_readyCond.notify_all();
    }
    return true;
  };

  // empties the decoder (a seek, or a stalled decoder): the EL starts again at
  // its next IRAP, the frames before it are shown without EL at once
  auto flushDecoder = [&] {
    AMediaCodec_flush(codec);
    // SC2: the EL pictures queued for frames before the seek go back
    if (m_sc2)
    {
      uint32_t what = DVFEL_SC2_FLUSH_EL;
      ioctl(dev, DVFEL_IOC_SC2_FLUSH, &what);
    }
    m_elOutputs = m_elInputs.load(); // the pictures in the decoder are gone
    inFlight.clear();
    m_elInFlight = 0;
    // pictures released to the reader before the flush
    AImage* image = nullptr;
    while (AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK)
      AImage_delete(image);
    slots.clear();
    metas.clear();
    skipped = 0;
    lastLabel = INT64_MIN;
    needIrap = true;
    gapWait = false;
    skipRasl = false;
    resendParams = true;
    std::lock_guard<std::mutex> lock(m_lock);
    for (auto& f : m_elFrames)
      ReleaseElFrame(f.second);
    m_elFrames.clear();
    m_noElBefore = INT64_MAX; // until the first IRAP of the EL
  };
  int stalls = 0;
  uint64_t idleOuts = 0;
  auto idleFrom = std::chrono::steady_clock::now();

  while (!m_stop)
  {
    ElPacket in;
    bool have = false;
    {
      std::unique_lock<std::mutex> lock(m_lock);
      // pace decoding by the display: stay at most EL_LEAD_US ahead of the
      // last requested frame; the pool bounds it too
      auto paced = [this] {
        // SC2: the display paces it: the pictures in the decoder and the ones
        // the kernel holds (queued ahead of their frames, on display) need
        // reader images
        if (m_sc2)
          // nothing with the kernel (start, seek): the decoder may need more
          // pictures for its first output than the bound (no fence to wait on)
          return m_sc2Held == 0 ? m_elInFlight < EL_POOL
                                : m_sc2Held < SC2_EL_AHEAD && m_sc2Held + m_elInFlight < m_sc2Buffers;
        // the pictures still in the decoder need pool buffers too (before
        // the first frame after a start or flush nothing can be evicted)
        if (static_cast<int>(m_elFrames.size()) + m_elInFlight >= EL_POOL)
          return false;
        return m_lastJobPts == INT64_MIN || m_elFrames.empty() ||
               m_elFrames.rbegin()->first < m_lastJobPts + EL_LEAD_US;
      };
      // flushes and gaps (no picture) are never held back
      auto ready = [&] {
        return !m_elQueue.empty() && (m_elQueue.front().flush || m_elQueue.front().gap || paced());
      };
      m_elCond.wait_for(lock, std::chrono::milliseconds(5), [&] { return m_stop || ready(); });
      if (m_stop)
        break;
      if (ready())
      {
        in = std::move(m_elQueue.front());
        m_elQueue.pop_front();
        have = true;
      }
    }
    if (!have)
    {
      drain(0);
      // the pool counts the pictures in the decoder: a decoder that keeps a
      // pool's worth and gives nothing out would block the feeding for good
      const uint64_t outs = m_elOutputs.load();
      const auto now = std::chrono::steady_clock::now();
      if (outs != idleOuts || m_elInFlight < EL_POOL)
      {
        idleOuts = outs;
        idleFrom = now;
      }
      else if (now - idleFrom > std::chrono::milliseconds(EL_STALL_MS))
      {
        if (stalls++ < 10)
          LOGW("EL decoder stalled (%d pictures in it, the pool full, no output for %d ms): flushed",
               m_elInFlight.load(), EL_STALL_MS);
        flushDecoder();
        idleFrom = now;
      }
      continue;
    }

    if (in.flush)
    {
      flushDecoder();
      continue;
    }
    if (in.gap)
    {
      // the EL pictures after it until the next IRAP may reference the
      // missing one: decoded, they would be broken (and the Amlogic decoder
      // then stalls), the frames get the mapping only
      if (!needIrap)
      {
        needIrap = true;
        gapWait = true;
        if (gapsLogged++ < 5)
          LOGI("access unit %lld us without EL: the EL waits for its next IRAP", (long long)in.pts);
      }
      std::lock_guard<std::mutex> lock(m_lock);
      m_noElPts.insert(in.pts);
      while (m_noElPts.size() > MAX_META)
        m_noElPts.erase(m_noElPts.begin());
      m_readyCond.notify_all();
      continue;
    }

    int type;
    bool endOfSeq;
    ScanNals(in.data, type, endOfSeq);
    // the access unit's parameter sets (base layer id only) replace the kept ones of their type
    bool hasSps = false;
    {
      std::map<int, std::vector<uint8_t>> found;
      ForEachNal(in.data.data(), in.data.size(), [&](const uint8_t* nal, size_t n) {
        if (n < 2)
          return;
        const int t = NalType(nal);
        const int layer = ((nal[0] & 1) << 5) | (nal[1] >> 3);
        if (layer != 0 || t < 32 || t > 34)
          return;
        if (t == 33)
          hasSps = true;
        static const uint8_t startCode[4] = {0, 0, 0, 1};
        auto& v = found[t];
        v.insert(v.end(), startCode, startCode + 4);
        v.insert(v.end(), nal, nal + n);
      });
      for (auto& f : found)
        params[f.first] = std::move(f.second);
    }
    if (type < 0)
      continue;
    bool decode = true;
    if (type >= 16 && type <= 23) // IRAP: BLA 16-18, IDR 19-20, CRA 21
    {
      if (resendParams && !hasSps && params.count(33))
      {
        std::vector<uint8_t> ps;
        for (auto& p : params)
          ps.insert(ps.end(), p.second.begin(), p.second.end());
        in.data.insert(in.data.begin(), ps.begin(), ps.end());
        if (paramsResent++ < 5)
          LOGI("EL parameter sets (%zu bytes) resent before the IRAP at %lld us after a flush", ps.size(),
               (long long)in.pts);
      }
      resendParams = false;
      skipRasl = type <= 18 || (type == 21 && needIrap);
      if (needIrap && !gapWait)
      {
        // frames shown before it (skipped leading pictures) get no EL
        std::lock_guard<std::mutex> lock(m_lock);
        m_noElBefore = in.pts;
      }
      needIrap = false;
      gapWait = false;
    }
    else if (needIrap || (skipRasl && (type == 8 || type == 9)))
    {
      decode = false;
    }
    if (endOfSeq)
      needIrap = true;

    if (!decode)
    {
      // after a start or flush the skipped pictures are the earliest pending
      // ones; after a gap the pictures decoded before it still come out
      if (!gapWait)
      {
        slots.insert(in.pts);
        skipped++;
      }
      std::lock_guard<std::mutex> lock(m_lock);
      m_noElPts.insert(in.pts);
      while (m_noElPts.size() > MAX_META)
        m_noElPts.erase(m_noElPts.begin());
      m_readyCond.notify_all();
      continue;
    }
    slots.insert(in.pts);
    metas[in.pts] = std::move(in.meta);
    while (metas.size() > 4 * EL_POOL) // never output, e.g. broken pictures
      metas.erase(metas.begin());

    // an input buffer; decoded pictures are taken out meanwhile. A decoder
    // that neither takes input nor gives output (seen once after a seek: 12
    // pictures in it, nothing out, for the rest of the film - this loop never
    // got to the next seek's flush either) is flushed after EL_STALL_MS, and
    // a flush queued meanwhile (a seek) is not kept waiting.
    ssize_t idx;
    const auto waitFrom = std::chrono::steady_clock::now();
    const uint64_t outsBefore = m_elOutputs.load();
    bool flushed = false;
    while ((idx = AMediaCodec_dequeueInputBuffer(codec, 0)) < 0 && !m_stop)
    {
      if (!drain(5000))
      {
        std::unique_lock<std::mutex> lock(m_lock);
        m_elCond.wait_for(lock, std::chrono::milliseconds(5));
      }
      bool seek;
      {
        std::lock_guard<std::mutex> lock(m_lock);
        seek = !m_elQueue.empty() && m_elQueue.front().flush;
      }
      // SC2: outputs wait while the display holds all images (e.g. pause)
      const bool stalled = !(m_sc2 && m_sc2Held >= SC2_EL_AHEAD) && m_elOutputs.load() == outsBefore &&
                           std::chrono::steady_clock::now() - waitFrom > std::chrono::milliseconds(EL_STALL_MS);
      if (seek || stalled)
      {
        if (stalled && stalls++ < 10)
          LOGW("EL decoder stalled (%d pictures in it, no output for %d ms): flushed", m_elInFlight.load(),
               EL_STALL_MS);
        flushDecoder();
        flushed = true;
        break;
      }
    }
    if (m_stop)
      break;
    if (flushed || idx < 0)
      continue; // this picture is dropped: the EL starts again at its next IRAP
    size_t cap = 0;
    uint8_t* p = AMediaCodec_getInputBuffer(codec, idx, &cap);
    const size_t size = std::min(cap, in.data.size());
    if (in.data.size() > cap && truncated++ < 10)
      LOGW("EL picture %lld us of %zu bytes truncated to the input buffer (%zu bytes)",
           (long long)in.pts, in.data.size(), cap);
    if (p)
      std::memcpy(p, in.data.data(), size);
    AMediaCodec_queueInputBuffer(codec, idx, 0, p ? size : 0, static_cast<uint64_t>(in.pts), 0);
    m_elInputs++;
    inFlight.insert(in.pts);
    m_elInFlight = static_cast<int>(inFlight.size());
    drain(0);
  }

  LOGI("hardware EL decoder stopped, %llu pictures imported (VICP avg %.1f ms), %llu import errors",
       (unsigned long long)imports, imports ? importUs / 1000.0 / imports : 0.0,
       (unsigned long long)importErrors);
}

bool dvfp::WaitForFrame(int64_t pts, ElFrame& el)
{
  std::unique_lock<std::mutex> lock(m_lock);
  // the display reached pts: let the paced EL decoder run ahead of it
  m_lastJobPts = pts;
  while (!m_elFrames.empty() && m_elFrames.begin()->first < pts - PTS_TOLERANCE_US)
  {
    ReleaseElFrame(m_elFrames.begin()->second);
    m_elFrames.erase(m_elFrames.begin());
  }
  m_noElPts.erase(m_noElPts.begin(), m_noElPts.lower_bound(pts - PTS_TOLERANCE_US));
  m_elCond.notify_all();

  // no EL will come: shown before the first decodable EL picture (after a
  // start or seek), its EL missing or not decodable, or the EL (in display
  // order) is past this frame already
  auto never = [&] {
    return (m_noElBefore != INT64_MIN && pts + PTS_TOLERANCE_US < m_noElBefore) ||
           m_noElPts.count(pts) != 0 ||
           (!m_elFrames.empty() && m_elFrames.rbegin()->first > pts + PTS_TOLERANCE_US &&
            FindPts(m_elFrames, pts) == m_elFrames.end());
  };
  if (never())
  {
    m_noElSkipped++;
    return false;
  }
  const bool found = m_readyCond.wait_for(lock, std::chrono::milliseconds(EL_WAIT_MS), [&] {
    return m_stop || FindPts(m_elFrames, pts) != m_elFrames.end() || never();
  });
  if (found && !m_stop && FindPts(m_elFrames, pts) == m_elFrames.end())
  {
    m_noElSkipped++;
    return false;
  }
  if (!found || m_stop)
  {
    if (!m_stop && m_noPairLogged < 40)
    {
      m_noPairLogged++;
      auto next = m_elFrames.lower_bound(pts);
      LOGI("no EL for pts %lld us: EL frames %zu [%lld..%lld] next %lld, EL queue %zu (newest queued "
           "%lld), decoder in %llu out %llu last out %lld",
           (long long)pts, m_elFrames.size(),
           (long long)(m_elFrames.empty() ? 0 : m_elFrames.begin()->first),
           (long long)(m_elFrames.empty() ? 0 : m_elFrames.rbegin()->first),
           (long long)(next == m_elFrames.end() ? -1 : next->first), m_elQueue.size(),
           (long long)(m_elQueue.empty() ? -1 : m_elQueue.back().pts),
           (unsigned long long)m_elInputs.load(), (unsigned long long)m_elOutputs.load(),
           (long long)m_elLastOut.load());
    }
    return false;
  }

  // the frame goes to the caller; everything older is not needed any more
  auto f = FindPts(m_elFrames, pts);
  el = std::move(f->second);
  f->second.buf = -1;
  for (auto it = m_elFrames.begin(), end = std::next(f); it != end;)
  {
    ReleaseElFrame(it->second);
    it = m_elFrames.erase(it);
  }
  return el.buf >= 0;
}

// ---------------------------------------------------------------------------
// GPU thread

// ---------------------------------------------------------------------------
// Zidoo (aml_dvfel, V4L2 transport, hardware EL)
#if DVFP_ZIDOO

void dvfp::ZidooElThread()
{
  pthread_setname_np(pthread_self(), "dvfp-zel");
  SetThreadNice("EL");
  uint32_t auId = 0;
  bool resync = false;   // after a flush: the EL decoder restarts at the next EL access unit
  bool disabled = false; // the kernel gave up the EL (the base layer goes on with the mapping)
  bool bound = false;    // the base layer decoder is bound to the session
  int logged = 0, firstAus = 0;
  // the NAL units the kernel's EL decoder refuses (see below): the RPU (NAL 62)
  // the access units carry for our own EL decoder (firmware v1.3.67: EINVAL)
  size_t stripMode = 1;
  bool stripFixed = false; // the first access unit the kernel took fixed it
  uint32_t epoch = 0; // of the packet being sent
  auto call = [&](uint32_t op, int64_t value, const std::vector<uint8_t>* data, uint32_t id) -> int {
    // never into the session of a later flush (ZidooRearm holds the lock)
    std::unique_lock<std::mutex> sess(m_zSessLock);
    if (m_zEpoch != epoch)
      return -ECANCELED;
    dvfel_zidoo_el el{};
    el.gen = m_zGen;
    el.op = op;
    el.value = value;
    if (data)
    {
      el.data = reinterpret_cast<uintptr_t>(data->data());
      el.size = static_cast<uint32_t>(data->size());
      el.au_id = id;
    }
    // EAGAIN: the kernel is disabling the EL or its pictures are in use; a
    // full EL queue may answer so as well: retried for up to a second
    for (int i = 0; i < 200 && !m_stop; i++)
    {
      if (ioctl(m_zDev, DVFEL_ZIOC_EL_CONTROL, &el) == 0)
        return 0;
      if (errno != EAGAIN && errno != EBUSY && errno != EINTR)
        return -errno;
      sess.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      sess.lock();
      if (m_zEpoch != epoch)
        return -ECANCELED;
      el.gen = m_zGen;
    }
    return -EAGAIN;
  };

  while (!m_stop)
  {
    ElPacket p;
    {
      std::unique_lock<std::mutex> lock(m_lock);
      m_elCond.wait(lock, [&] { return m_stop || !m_elQueue.empty(); });
      if (m_stop)
        break;
      p = std::move(m_elQueue.front());
      m_elQueue.pop_front();
      epoch = m_zEpoch;
    }
    if (p.flush)
    {
      // a new session (ZidooRearm): a new EL decoder in the kernel, the ids
      // from 1 again, after the new decoder bound
      auId = 0;
      bound = false;
      resync = false;
      disabled = false;
      firstAus = 0;
      continue;
    }
    if (disabled || m_zFatal || p.pts < 0)
      continue;
    if (resync)
    {
      // a seek: the EL decoder starts again at the first EL access unit (an
      // IRAP, the base layer restarts at one); the frames before get none
      if (p.gap)
        continue;
      const int r = call(DVFEL_ZEL_RESYNC, p.pts, nullptr, 0);
      if (r == 0 || r == -EALREADY)
      {
        m_zResyncs++;
        auId = 0;
        resync = false;
        LOGI("EL resynced at %lld us", (long long)p.pts);
      }
      else
      {
        // -ERANGE: a seek backwards (the kernel's EL floor only moves on);
        // the base layer goes on with the mapping only
        m_zElErrors++;
        disabled = true;
        LOGW("EL resync at %lld us failed: %s; the base layer without EL from here", (long long)p.pts,
             strerror(-r));
        continue;
      }
    }
    if (p.gap)
    {
      // an access unit without EL: its frame waits for none
      const int r = call(DVFEL_ZEL_NO_EL, p.pts, nullptr, 0);
      if (r == 0)
        m_zElNoEl++;
      else if (r != -ECANCELED && logged++ < 10)
        LOGW("EL_CONTROL no-EL at %lld us: %s", (long long)p.pts, strerror(-r));
      continue;
    }
    if (p.data.empty() || p.data.size() > (4u << 20))
      continue;
    if (!bound)
    {
      // the kernel takes EL access units only once the base layer decoder is
      // bound to the session (it starts after dvfp_open returned)
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
      dvfel_zidoo_caps caps;
      while (!m_stop && std::chrono::steady_clock::now() < until)
      {
        if (ZidooCaps(m_zDev, caps) && (caps.state & DVFEL_ZSTATE_BOUND))
        {
          bound = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      if (!bound)
        LOGW("the decoder did not bind within 3 s (state %#x): EL access units sent anyway", caps.state);
      bound = true;
    }
    if (firstAus < 3)
    {
      // what the first access units carry (NAL unit types)
      std::string types;
      ForEachNal(p.data.data(), p.data.size(), [&](const uint8_t* nal, size_t n) {
        types += std::to_string(n >= 2 ? NalType(nal) : -1) + " ";
      });
      LOGI("EL access unit %u: %zu bytes, %lld us, NAL units %s", auId + 1, p.data.size(), (long long)p.pts,
           types.c_str());
      firstAus++;
    }
    // what the kernel's EL decoder takes: tried on the first refusals, from
    // the access unit as it is to plain slices (bit 1: no NAL 48..63 such as
    // the RPU, 2: no SEI, 4: no access unit delimiter)
    auto strip = [](const std::vector<uint8_t>& in, int what) {
      std::vector<uint8_t> out;
      out.reserve(in.size());
      ForEachNal(in.data(), in.size(), [&](const uint8_t* nal, size_t n) {
        const int t = n >= 2 ? NalType(nal) : -1;
        if (((what & 1) && t >= 48) || ((what & 2) && (t == 39 || t == 40)) || ((what & 4) && t == 35))
          return;
        out.insert(out.end(), START_CODE, START_CODE + 4);
        out.insert(out.end(), nal, nal + n);
      });
      return out;
    };
    static const int variants[] = {0, 1, 3, 7};
    int r = -EINVAL;
    for (size_t v = stripMode; v < sizeof(variants) / sizeof(variants[0]); v++)
    {
      const std::vector<uint8_t> au = variants[v] ? strip(p.data, variants[v]) : std::vector<uint8_t>();
      // an id is used only by an access unit the kernel took (they count up from 1)
      r = call(DVFEL_ZEL_AU, p.pts, variants[v] ? &au : &p.data, auId + 1);
      if (r != -EINVAL || stripFixed)
      {
        if (r == 0 && !stripFixed)
        {
          stripFixed = true;
          stripMode = v;
          LOGI("the kernel takes the EL access units with strip mode %d", variants[v]);
        }
        break;
      }
    }
    if (r == 0)
    {
      auId++;
      m_zElAus++;
      m_elInputs++;
      continue;
    }
    if (r == -ECANCELED)
      continue; // from before a flush
    m_zElErrors++;
    if (r == -EPIPE)
    {
      disabled = true;
      LOGW("the kernel disabled the EL at %lld us: the base layer with the mapping only from here",
           (long long)p.pts);
    }
    else if (logged++ < 10)
    {
      LOGW("EL_CONTROL access unit %u (%zu bytes, %lld us): %s", auId + 1, p.data.size(), (long long)p.pts,
           strerror(-r));
    }
  }
}

bool dvfp::ZidooRearm()
{
  // m_zSessLock held
  const int dev = m_zDev;
  if (dev < 0)
    return false;
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t old = m_zGen;
  if (old)
  {
    // DISARM unregisters the buffers too (the kernel waits for the jobs in work)
    dvfel_zidoo_session disarm{old, 0};
    if (ioctl(dev, DVFEL_ZIOC_DISARM, &disarm) < 0)
      ioctl(dev, DVFEL_IOC_UNREG_BUFS);
  }
  else
  {
    // registered at the start, not armed (a decoder was open then); or a
    // re-arm that failed before: the buffers anew all the same
    ioctl(dev, DVFEL_IOC_UNREG_BUFS);
  }
  m_zGen = 0;
  dvfel_reg_bufs reg = m_zReg;
  if (ioctl(dev, DVFEL_IOC_REG_BUFS, &reg) < 0)
  {
    m_zRearmFailed++;
    LOGE("re-arm: REG_BUFS failed: %s", strerror(errno));
    return false;
  }
  // EBUSY while the flushed decoder is still bound: the player stops it
  // before (a decoder restart), or it is let go within a second
  dvfel_zidoo_session arm{};
  int r = -1, busy = 0;
  for (int i = 0; i < 100; i++)
  {
    arm = {0, m_zArmFlags};
    r = ioctl(dev, DVFEL_ZIOC_ARM_V4L2, &arm);
    if (r == 0 || errno != EBUSY)
      break;
    busy++;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (r < 0 || !arm.gen)
  {
    const int e = errno;
    m_zRearmFailed++;
    dvfel_zidoo_caps caps;
    ZidooCaps(dev, caps);
    LOGE("re-arm: ARM_V4L2 failed: %s (decoder %d, state %#x)", r < 0 ? strerror(e) : "no generation",
         caps.decoder, caps.state);
    ioctl(dev, DVFEL_IOC_UNREG_BUFS);
    return false;
  }
  m_zGen = arm.gen;
  m_zSessions++;
  m_zRearms++;
  LOGI("session %u armed for the next decoder start (after %u) in %lld ms%s", arm.gen, old,
       (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
           .count(),
       busy ? ", waited for the old decoder" : "");
  return true;
}

void dvfp::ZidooGpuThread(std::promise<bool> ready)
{
  pthread_setname_np(pthread_self(), "dvfp-gpu");
  SetThreadNice("GPU");
  bool announced = false;
  auto fail = [&](const char* what) {
    LOGE("%s", what);
    if (!announced)
      ready.set_value(false);
    announced = true;
  };
  constexpr int N = DVFEL_ZIDOO_BUFS;
  int dev = -1, ion = -1;
  uint32_t gen = 0;
  bool registered = false;
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  struct felgpu* fel = nullptr;
  dvfel_reg_bufs reg{};
  for (int i = 0; i < DVFEL_MAX_BUFS; i++)
    reg.in_fd[i] = reg.out_fd[i] = reg.el_fd[i] = -1;
  GLuint tin[N]{}, tout[N]{}, fout[N]{}, tel[N]{};
  EGLImageKHR images[3 * N]{};
  int nimg = 0;

  auto createImage = PFNEGLCREATEIMAGEKHRPROC(eglGetProcAddress("eglCreateImageKHR"));
  auto destroyImage = PFNEGLDESTROYIMAGEKHRPROC(eglGetProcAddress("eglDestroyImageKHR"));
  auto targetTexture =
      PFNGLEGLIMAGETARGETTEXTURE2DOESPROC(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  EGLint fourcc = DRM_FORMAT_ABGR8888;
  bool quiet = false;
  auto importTex = [&](int fd, int width, int height) -> GLuint {
    const EGLint attr[] = {EGL_WIDTH, width, EGL_HEIGHT, height,
                           EGL_LINUX_DRM_FOURCC_EXT, fourcc,
                           EGL_DMA_BUF_PLANE0_FD_EXT, fd,
                           EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                           EGL_DMA_BUF_PLANE0_PITCH_EXT, width * 4,
                           EGL_NONE};
    EGLImageKHR img = createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attr);
    if (img == EGL_NO_IMAGE_KHR)
    {
      const EGLint e = eglGetError();
      if (!quiet)
        LOGE("eglCreateImageKHR(fd %d, %dx%d) failed: %#x", fd, width, height, e);
      return 0;
    }
    images[nimg++] = img;
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    targetTexture(GL_TEXTURE_2D, img);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const GLenum err = glGetError();
    if (err == GL_NO_ERROR)
      return tex;
    if (!quiet)
      LOGE("binding the EGL image of fd %d failed: %#x", fd, err);
    glDeleteTextures(1, &tex);
    return 0;
  };
  // out[i] as the texture and framebuffer the GPU writes
  auto importTarget = [&](int i) -> bool {
    tout[i] = reg.out_fd[i] >= 0 ? importTex(reg.out_fd[i], m_width, m_height) : 0;
    if (!tout[i])
      return false;
    glGenFramebuffers(1, &fout[i]);
    glBindFramebuffer(GL_FRAMEBUFFER, fout[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tout[i], 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  };

  do
  {
    if (!createImage || !destroyImage || !targetTexture)
    {
      fail("EGL image extensions missing");
      break;
    }
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min))
    {
      fail("eglInitialize failed");
      break;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctxAttr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctxAttr);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
    {
      fail("cannot create a surfaceless GLES 3.2 context");
      break;
    }

    dev = open(DVFEL_DEV, O_RDWR | O_CLOEXEC);
    ion = open(ION_DEV, O_RDONLY | O_CLOEXEC);
    const int heapId = ion >= 0 ? IonHeapId(ion) : -1;
    dvfel_zidoo_caps caps;
    if (dev < 0 || heapId < 0)
    {
      fail("cannot open /dev/dvfel or find the codec_mm ION heap");
      break;
    }
    if (!ZidooCaps(dev, caps))
    {
      fail("QUERY_CAPS failed");
      break;
    }
    if (caps.registered || caps.decoder >= 0 || (caps.state & DVFEL_ZSTATE_ARMED))
    {
      // another player (the Zidoo player) holds the bridge
      LOGE("the kernel's FEL bridge is in use (registered %u, decoder %d, state %#x)", caps.registered,
           caps.decoder, caps.state);
      fail("FEL bridge busy");
      break;
    }

    // RGB10_A2 import as in GpuThread, tried on the first output buffer
    const int want10 = PropInt(PROP_RGB10, 1);
    const int firstImage = nimg;
    bool imported10 = false;
    if (want10)
    {
      fourcc = DRM_FORMAT_ABGR2101010;
      quiet = true;
      reg.out_fd[0] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      imported10 = importTarget(0);
      quiet = false;
    }
    const int taps = PropInt("debug.dvfp.taps", EL_TAPS) == 4 ? 4 : EL_TAPS;
    bool rgb10 = imported10 && want10 != 2;
    if (rgb10)
      fel = felgpu_create_fmt(m_width, m_height, taps, FELGPU_BUF_RGB10A2);
    if (!fel)
    {
      if (want10)
      {
        glDeleteFramebuffers(1, &fout[0]);
        glDeleteTextures(1, &tout[0]);
        fout[0] = tout[0] = 0;
        while (nimg > firstImage)
          destroyImage(dpy, images[--nimg]);
        while (glGetError() != GL_NO_ERROR)
        {
        }
        fourcc = DRM_FORMAT_ABGR8888;
        rgb10 = false;
      }
      fel = felgpu_create(m_width, m_height, taps);
    }
    if (!fel)
    {
      fail("felgpu_create failed");
      break;
    }
    reg.width = m_width;
    reg.height = m_height;
    reg.count = N;
    reg.el_width = m_elWidth;
    reg.el_height = m_elHeight;
    bool ok = true;
    for (int i = 0; i < N && ok; i++)
    {
      reg.in_fd[i] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      tin[i] = reg.in_fd[i] >= 0 ? importTex(reg.in_fd[i], m_width, m_height) : 0;
      if (reg.out_fd[i] < 0)
        reg.out_fd[i] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      ok = tin[i] && (tout[i] || importTarget(i));
      reg.el_fd[i] = ok ? IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_elWidth, m_elHeight)) : -1;
      tel[i] = reg.el_fd[i] >= 0 ? importTex(reg.el_fd[i], m_elWidth, m_elHeight) : 0;
      ok = ok && tel[i];
    }
    if (!ok)
    {
      LOGE("ION allocation from heap %d or its import failed: %s", heapId, strerror(errno));
      fail("cannot allocate or import the frame buffers");
      break;
    }
    glFinish();
    if (ioctl(dev, DVFEL_IOC_REG_BUFS, &reg) < 0)
    {
      LOGE("REG_BUFS failed: %s", strerror(errno));
      fail("cannot register the buffers");
      break;
    }
    registered = true;
    // prepared execution (BEGIN_EXECUTE starts the GPU budget), the EL decoded
    // by the kernel, optional (a failing EL leaves the base layer with the
    // mapping) and sparse (access units without EL declared)
    const uint32_t flags = DVFEL_ZARM_PREPARED | DVFEL_ZARM_HW_EL | DVFEL_ZARM_EL_OPTIONAL | DVFEL_ZARM_SPARSE;
    dvfel_zidoo_session arm{};
    int r = -1;
    for (int i = 0; i < 100; i++) // EBUSY while a decoder is being set up: up to 1 s
    {
      arm = {0, flags};
      r = ioctl(dev, DVFEL_ZIOC_ARM_V4L2, &arm);
      if (r == 0 || errno != EBUSY)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const int armErr = r < 0 ? errno : 0;
    if (armErr == EBUSY)
    {
      // a decoder is open (VLC: its HEVC decoder, before the first access unit
      // showed the Dolby Vision): the session is armed when the player restarts
      // the decoder (dvfp_restart_on_flush, dvfp_flush between stop and start)
      ZidooCaps(dev, caps);
      LOGI("ARM_V4L2 busy (a decoder is open: path %d, state %#x, vfm %u): the session is armed at the decoder's "
           "restart",
           caps.decoder, caps.state, caps.vfm_active);
      arm.gen = 0;
    }
    else if (r < 0 || !arm.gen)
    {
      LOGE("ARM_V4L2 (flags %#x) failed: %s", flags, r < 0 ? strerror(armErr) : "no generation");
      fail("cannot arm the FEL session");
      break;
    }
    gen = arm.gen;
    m_zReg = reg;
    m_zArmFlags = flags;
    m_zGen = gen;
    m_zDev = dev;
    m_zSessions = gen ? 1 : 0;
    ready.set_value(true);
    announced = true;
    LOGI("GPU compositor ready (%s), session %u%s (flags %#x), %dx%d + EL %dx%d, buffers imported as %s",
         reinterpret_cast<const char*>(glGetString(GL_RENDERER)), gen, gen ? " armed" : " registered, not armed yet",
         flags, m_width, m_height, m_elWidth, m_elHeight, rgb10 ? "RGB10_A2" : "RGBA8");

    std::shared_ptr<felgpu_meta> current;
    int dither = -1, demo = -1, noGpu = 0;
    auto nextCheck = std::chrono::steady_clock::now();
    auto nextOverlay = nextCheck;
    bool bound = false, ended = false;
    int errLogged = 0, traceLeft = 0;
    int64_t boundNs = 0;
    uint32_t lastGen = gen;
    struct Cadence
    {
      int64_t since{0}, lastNs{0}, lastPts{0}, step{0};
      int n{0}, slow{0}, ptsJumps{0}, gpuN{0}, leadN{0}, leadShort{0};
      double maxGap{0}, gapSum{0}, gpuSum{0}, gpuMax{0}, leadMin{0}, leadSum{0};
    } cad;
    cad.since = NowNs();
    while (!m_stop)
    {
      if (m_zGen != lastGen && m_zGen)
      {
        // a new session (a seek): its decoder binds anew
        lastGen = m_zGen;
        bound = ended = false;
        current = nullptr;
      }
      if (std::chrono::steady_clock::now() >= nextCheck)
      {
        nextCheck += std::chrono::seconds(1);
        const int d = std::clamp(PropInt(PROP_DITHER, 1), 0, 2);
        if (d != dither)
        {
          dither = d;
          felgpu_set_dither(fel, d);
        }
        const int menu = DemoFile();
        const int dm = menu >= 0 ? menu : m_demo || PropInt(PROP_DEMO, 0) == 1 ? 1 : 0;
        if (dm != demo)
        {
          demo = dm;
          felgpu_set_demo(fel, dm);
          for (int line = 0; line < 2 * FELGPU_OVERLAY_LINES; line++)
            felgpu_set_overlay(fel, line, "");
          if (FILE* f = fopen(AppFile("dvfp_fel").c_str(), "w"))
          {
            fprintf(f, "demo=%d\n", dm);
            fclose(f);
          }
          LOGI("demo mode %d", dm);
        }
        noGpu = PropInt(PROP_NOGPU, 0) == 1;
      }

      dvfel_job job{};
      job.timeout_ms = 100;
      if (ioctl(dev, DVFEL_IOC_WAIT_JOB, &job) < 0)
      {
        const int e = errno;
        if (e == ETIMEDOUT || e == EINTR || e == ECANCELED)
          continue;
        if (e == EIO && !ended)
        {
          // the kernel ended the session: the decoder stopped (end of the
          // playback, as with the Zidoo player), or a frame came too late
          ended = true;
          LOGI("the kernel ended the FEL session (WAIT_JOB: EIO)%s",
               m_zFatal ? " after a late frame" : ": the decoder stopped");
        }
        else if (e != EIO && !((ended || !m_zGen) && e == ENODEV) && errLogged++ < 10)
        {
          LOGW("WAIT_JOB: %s", strerror(e));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        continue;
      }
      if (!bound)
      {
        bound = true;
        boundNs = NowNs();
        traceLeft = 125; // the first ~5 s, one line per frame (debug)
        LOGI("the decoder is bound: first frame %ux%u at %lld us, flags %#x", job.width, job.height,
             (long long)job.pts_us, job.flags);
      }
      double tGap = -1, tLead = -1, tGpu = -1; // this job, for the start's trace
      {
        // the frames' cadence as the kernel hands them out, every 5 s: the
        // gaps between jobs (the decoder and the kernel's composition chain)
        // and their pts steps (frames skipped or out of order)
        const int64_t now = NowNs();
        if (cad.lastNs)
        {
          const double gapMs = (now - cad.lastNs) / 1e6;
          tGap = gapMs;
          cad.maxGap = std::max(cad.maxGap, gapMs);
          cad.gapSum += gapMs;
          if (gapMs > 50)
            cad.slow++;
          const int64_t step = static_cast<int64_t>(job.pts_us) - cad.lastPts;
          if (cad.step <= 0 && step > 0)
            cad.step = step;
          if (step <= 0 || (cad.step > 0 && step > cad.step * 3 / 2))
            cad.ptsJumps++;
        }
        cad.lastNs = now;
        cad.lastPts = static_cast<int64_t>(job.pts_us);
        cad.n++;
        if (now - cad.since >= 5000000000LL)
        {
          if (cad.n > 1)
            LOGD("cadence: %d jobs in %.1f s, gap avg %.1f max %.1f ms, %d over 50 ms, %d pts jumps (step %lld us); "
                 "gpu avg %.1f max %.1f ms; input lead min %.0f avg %.0f ms, %d under 100 ms",
                 cad.n, (now - cad.since) / 1e9, cad.gapSum / (cad.n - 1), cad.maxGap, cad.slow, cad.ptsJumps,
                 (long long)cad.step, cad.gpuN ? cad.gpuSum / cad.gpuN : 0.0, cad.gpuMax, cad.leadMin,
                 cad.leadN ? cad.leadSum / cad.leadN : 0.0, cad.leadShort);
          const int64_t lastNs = cad.lastNs, lastPts = cad.lastPts, step = cad.step;
          cad = {};
          cad.since = now;
          cad.lastNs = lastNs;
          cad.lastPts = lastPts;
          cad.step = step;
        }
      }
      const int64_t pts = static_cast<int64_t>(job.pts_us);
      const bool haveEl = (job.flags & DVFEL_ZJOB_EL) != 0;
      if (job.flags & DVFEL_ZJOB_EL_MISSING)
        m_zElMissing++;
      std::shared_ptr<felgpu_meta> meta;
      {
        std::lock_guard<std::mutex> lock(m_lock);
        auto m = FindPts(m_metaByPts, pts);
        if (m != m_metaByPts.end())
        {
          meta = m->second;
          // the frames come in display order: the older mappings are done
          m_metaByPts.erase(m_metaByPts.begin(), m);
        }
        // the input's lead: how long before this job its access unit came
        auto c = FindPts(m_zCommitNs, pts);
        if (c != m_zCommitNs.end())
        {
          const double leadMs = (NowNs() - c->second) / 1e6;
          tLead = leadMs;
          cad.leadMin = cad.leadN ? std::min(cad.leadMin, leadMs) : leadMs;
          cad.leadSum += leadMs;
          cad.leadN++;
          if (leadMs < 100)
            cad.leadShort++;
          m_zCommitNs.erase(m_zCommitNs.begin(), c);
        }
      }
      if (!meta && m_noCrcLogged < 10)
      {
        m_noCrcLogged++;
        LOGI("frame at %lld us (flags %#x): no RPU of that pts", (long long)pts, job.flags);
      }

      dvfel_zidoo_begin begin{m_zGen.load(), job.id};
      if (ioctl(dev, DVFEL_ZIOC_BEGIN, &begin) < 0)
      {
        // more than 1 s after its post, or the session changed: the kernel
        // shows it without us
        m_zBeginErrors++;
        if (errLogged++ < 10)
          LOGW("BEGIN_EXECUTE of job %u (%lld us): %s", job.id, (long long)pts, strerror(errno));
        continue;
      }
      dvfel_job_done done{job.id, DVFEL_DONE_PASSTHROUGH};
      if (job.buf < static_cast<uint32_t>(N) && meta && !noGpu)
      {
        const auto t0 = std::chrono::steady_clock::now();
        if (haveEl && meta->use_el)
        {
          if (meta != current)
          {
            felgpu_set_meta(fel, meta.get());
            current = meta;
          }
          felgpu_set_el_tex(fel, tel[job.buf]);
          m_composed++;
          m_elDecoded++;
        }
        else
        {
          // no EL picture for the frame: its mapping without the residual
          felgpu_meta mapping = *meta;
          mapping.use_el = 0;
          felgpu_set_meta(fel, &mapping);
          current = nullptr;
          m_mappedOnly++;
          m_passthrough++;
        }
        felgpu_set_active_area(fel, meta->l5[0] >= 0 ? meta->l5 : nullptr);
        felgpu_run(fel, tin[job.buf], fout[job.buf]);
        glFinish();
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        felgpu_stats stats;
        if (demo == 1 && felgpu_get_stats(fel, &stats) && std::chrono::steady_clock::now() >= nextOverlay)
        {
          nextOverlay = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
          SetDemoOverlay(fel, stats, *meta);
        }
        {
          std::lock_guard<std::mutex> lock(m_lock);
          m_gpuMsSum += ms;
          m_gpuMsMax = std::max(m_gpuMsMax, ms);
        }
        if (m_gpuMs.size() < 1000000)
          m_gpuMs.push_back(ms);
        cad.gpuN++;
        cad.gpuSum += ms;
        cad.gpuMax = std::max<double>(cad.gpuMax, ms);
        tGpu = ms;
        done.status = DVFEL_DONE_COMPOSED;
      }
      else
      {
        m_passthrough++;
        m_noCrc++;
      }
      const int doneRet = ioctl(dev, DVFEL_IOC_JOB_DONE, &done);
      if (traceLeft > 0)
      {
        // the start, frame by frame: where its time goes
        traceLeft--;
        LOGD("start %3d: +%5.0f ms pts %8lld ms gap %5.1f gpu %5.1f lead %5.0f flags %#x%s", 125 - traceLeft,
             (NowNs() - boundNs) / 1e6, (long long)(pts / 1000), tGap, tGpu, tLead, job.flags,
             doneRet < 0 ? " DONE-ERR" : "");
      }
      if (doneRet < 0)
      {
        m_zDoneErrors++;
        if (errno == ETIMEDOUT && !m_zFatal)
        {
          m_zFatal = true;
          LOGE("job %u composed after the kernel's gpu_timeout_ms: the FEL session failed", job.id);
        }
        else if (errno != ENODEV && errno != ECANCELED && errLogged++ < 10)
        {
          // (ENODEV, ECANCELED: the decoder stopped with the job in work, a seek)
          LOGW("JOB_DONE of job %u: %s", job.id, strerror(errno));
        }
      }
    }
  } while (false);

  if (dev >= 0)
  {
    std::lock_guard<std::mutex> sess(m_zSessLock);
    m_zDev = -1;
    gen = m_zGen;
    if (gen)
    {
      // DISARM unregisters as well
      dvfel_zidoo_session disarm{gen, 0};
      if (ioctl(dev, DVFEL_ZIOC_DISARM, &disarm) < 0)
      {
        LOGW("DISARM of session %u: %s", gen, strerror(errno));
        ioctl(dev, DVFEL_IOC_UNREG_BUFS);
      }
    }
    else if (registered)
    {
      ioctl(dev, DVFEL_IOC_UNREG_BUFS);
    }
    close(dev);
  }
  m_zGen = 0;
  if (fel)
    felgpu_destroy(fel);
  if (ctx != EGL_NO_CONTEXT)
  {
    glDeleteFramebuffers(N, fout);
    glDeleteTextures(N, tin);
    glDeleteTextures(N, tout);
    glDeleteTextures(N, tel);
    for (int i = 0; i < nimg; i++)
      destroyImage(dpy, images[i]);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
  }
  for (int i = 0; i < DVFEL_MAX_BUFS; i++)
  {
    if (reg.in_fd[i] >= 0)
      close(reg.in_fd[i]);
    if (reg.out_fd[i] >= 0)
      close(reg.out_fd[i]);
    if (reg.el_fd[i] >= 0)
      close(reg.el_fd[i]);
  }
  if (ion >= 0)
    close(ion);
  if (!announced)
    ready.set_value(false);
}

#endif // DVFP_ZIDOO

void dvfp::GpuThread(std::promise<bool> ready)
{
  pthread_setname_np(pthread_self(), "dvfp-gpu");
  SetThreadNice("GPU");
  bool announced = false;
  auto fail = [&](const char* what) {
    LOGE("%s", what);
    if (!announced)
      ready.set_value(false);
    announced = true;
  };

  int dev = -1, ion = -1;
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  struct felgpu* fel = nullptr;
  dvfel_reg_bufs2 reg2{};
  dvfel_reg_bufs& reg = reg2.base;
  for (int i = 0; i < DVFEL_MAX_BUFS; i++)
    reg.in_fd[i] = reg.out_fd[i] = reg.el_fd[i] = -1;
  for (int i = 0; i < DVFEL_MAX_OUT; i++)
    reg2.lin_fd[i] = -1;
  GLuint tin[GPU_BUFFERS]{}, tel[EL_POOL]{};
  GLuint tlin[DVFEL_MAX_OUT]{}, flin[DVFEL_MAX_OUT]{};
  EGLImageKHR images[GPU_BUFFERS + EL_POOL + DVFEL_MAX_OUT]{};
  int nimg = 0;
  // the display shows the composed frames directly: one display buffer per
  // kernel slot, the job names the one to write
  const int nLin = std::atoi(ReadLine("/sys/module/dvfel/parameters/slots").c_str());

  auto createImage = PFNEGLCREATEIMAGEKHRPROC(eglGetProcAddress("eglCreateImageKHR"));
  auto destroyImage = PFNEGLDESTROYIMAGEKHRPROC(eglGetProcAddress("eglDestroyImageKHR"));
  auto targetTexture =
      PFNGLEGLIMAGETARGETTEXTURE2DOESPROC(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  // how the buffers are imported: their word in four bytes or as its 10-bit components (see below)
  EGLint fourcc = DRM_FORMAT_ABGR8888;
  bool quiet = false; // a refused import is no error: the RGB10_A2 attempt
  auto importTex = [&](int fd, int width, int height) -> GLuint {
    const EGLint attr[] = {EGL_WIDTH, width, EGL_HEIGHT, height,
                           EGL_LINUX_DRM_FOURCC_EXT, fourcc,
                           EGL_DMA_BUF_PLANE0_FD_EXT, fd,
                           EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                           EGL_DMA_BUF_PLANE0_PITCH_EXT, width * 4,
                           EGL_NONE};
    EGLImageKHR img = createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attr);
    if (img == EGL_NO_IMAGE_KHR)
    {
      const EGLint e = eglGetError();
      if (!quiet)
        LOGE("eglCreateImageKHR(fd %d, %dx%d) failed: %#x", fd, width, height, e);
      return 0;
    }
    images[nimg++] = img;
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    targetTexture(GL_TEXTURE_2D, img);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // felgpu's gathers reach over the edges of RGB10_A2 buffers
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const GLenum err = glGetError();
    if (err == GL_NO_ERROR)
      return tex;
    if (!quiet)
      LOGE("binding the EGL image of fd %d failed: %#x", fd, err);
    glDeleteTextures(1, &tex);
    return 0;
  };
  // display buffer i (reg2.lin_fd) as the texture and the framebuffer the GPU writes
  auto importTarget = [&](int i) -> bool {
    tlin[i] = reg2.lin_fd[i] >= 0 ? importTex(reg2.lin_fd[i], m_width, m_height) : 0;
    if (!tlin[i])
      return false;
    glGenFramebuffers(1, &flin[i]);
    glBindFramebuffer(GL_FRAMEBUFFER, flin[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tlin[i], 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  };

  do
  {
    if (nLin < 2 || nLin > DVFEL_MAX_OUT)
    {
      fail("unexpected dvfel slots parameter");
      break;
    }
    if (!createImage || !destroyImage || !targetTexture)
    {
      fail("EGL image extensions missing");
      break;
    }
    // the process' default display; it is never terminated here
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min))
    {
      fail("eglInitialize failed");
      break;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    // a high priority context (EGL_IMG_context_priority) made it worse: p95 38 -> 53 ms
    const EGLint ctxAttr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctxAttr);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
    {
      fail("cannot create a surfaceless GLES 3.2 context");
      break;
    }

    dev = open(DVFEL_DEV, O_RDWR | O_CLOEXEC);
    ion = open(ION_DEV, O_RDONLY | O_CLOEXEC);
    const int heapId = ion >= 0 ? IonHeapId(ion) : -1;
    if (dev < 0 || heapId < 0)
    {
      fail("cannot open /dev/dvfel or find the codec_mm ION heap");
      break;
    }

    // The buffers' word Cr | Cb << 10 | Y << 20 is DRM_FORMAT_ABGR2101010 (GL_RGB10_A2 with R = Cr,
    // G = Cb, B = Y). Imported so, felgpu composes the same picture with fewer texture operations
    // (felgpu.h, FELGPU_BUF_RGB10A2; on the S928X 26 instead of 33.5 ms a 4K frame). The GPU can;
    // whether a firmware's driver imports the format for a render target shows on the first display
    // buffer. If it does not (or felgpu's shaders for it fail there), the buffers are RGBA8 as before.
    const int want10 = PropInt(PROP_RGB10, 1);
    const int firstImage = nimg;
    bool imported10 = false;
    if (want10)
    {
      fourcc = DRM_FORMAT_ABGR2101010;
      quiet = true;
      reg2.lin_fd[0] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      imported10 = importTarget(0);
      quiet = false;
    }
    // test: debug.dvfp.taps 4 (Lanczos-2 EL upsampling, not bit exact with 6)
    const int taps = PropInt("debug.dvfp.taps", EL_TAPS) == 4 ? 4 : EL_TAPS;
    bool rgb10 = imported10 && want10 != 2;
    if (rgb10)
      fel = felgpu_create_fmt(m_width, m_height, taps, FELGPU_BUF_RGB10A2);
    if (!fel)
    {
      if (want10)
      {
        LOGI("the buffers stay RGBA8: %s",
             !imported10 ? "the driver does not import RGB10_A2 render targets"
                         : want10 == 2 ? "debug.dvfp.rgb10 2" : "felgpu's RGB10_A2 shaders failed");
        // what the attempt left; the buffer itself is imported again below
        glDeleteFramebuffers(1, &flin[0]);
        glDeleteTextures(1, &tlin[0]);
        flin[0] = tlin[0] = 0;
        while (nimg > firstImage)
          destroyImage(dpy, images[--nimg]);
        while (glGetError() != GL_NO_ERROR)
        {
        }
        fourcc = DRM_FORMAT_ABGR8888;
        rgb10 = false;
      }
      fel = felgpu_create(m_width, m_height, taps);
    }
    if (!fel)
    {
      fail("felgpu_create failed");
      break;
    }
    reg.width = m_width;
    reg.height = m_height;
    reg.count = GPU_BUFFERS;
    bool ok = true;
    for (int i = 0; i < GPU_BUFFERS && ok; i++)
    {
      reg.in_fd[i] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      tin[i] = reg.in_fd[i] >= 0 ? importTex(reg.in_fd[i], m_width, m_height) : 0;
      ok = tin[i] != 0;
    }
    // the display buffers the GPU writes (the first may be there already)
    for (int i = 0; i < nLin && ok; i++)
    {
      if (tlin[i])
        continue;
      if (reg2.lin_fd[i] < 0)
        reg2.lin_fd[i] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_width, m_height));
      ok = importTarget(i);
    }
    // the pool the kernel decompresses the EL pictures into
    for (int i = 0; i < EL_POOL && ok; i++)
    {
      m_elPoolFd[i] = IonAlloc(ion, heapId, DVFEL_BUF_SIZE(m_elWidth, m_elHeight));
      tel[i] = m_elPoolFd[i] >= 0 ? importTex(m_elPoolFd[i], m_elWidth, m_elHeight) : 0;
      ok = tel[i] != 0;
    }
    if (!ok)
    {
      LOGE("ION allocation of %d bytes from heap %d or its import failed: %s",
           (int)DVFEL_BUF_SIZE(m_width, m_height), heapId, strerror(errno));
      fail("cannot allocate or import the frame buffers");
      break;
    }
    glFinish();
    // routes the video composer through dvfel (kernel vc_path 2)
    reg2.out_count = nLin;
    if (ioctl(dev, DVFEL_IOC_REG_BUFS2, &reg2) < 0)
    {
      fail("DVFEL_IOC_REG_BUFS2 failed");
      break;
    }
    {
      // lead time: the player renders the frames ahead, the kernel holds them
      // back to their vsync (more time for the GPU); old modules: none
      std::string lead = ReadLine("/sys/module/dvfel/parameters/out_lead_ms");
      const int ms = std::clamp(PropInt(PROP_LEAD, lead.empty() ? 0 : std::atoi(lead.c_str())), 0, 500);
      uint32_t us = uint32_t(ms) * 1000;
      if (ms > 0 && ioctl(dev, DVFEL_IOC_SET_LEAD, &us) == 0)
        m_leadUs = int(us);
      LOGI("lead time %d ms%s", m_leadUs / 1000, ms > 0 && !m_leadUs ? " (not supported by the module)" : "");
    }
    ready.set_value(true);
    announced = true;
    LOGI("GPU compositor ready (%s), %d display buffers (direct), buffers imported as %s",
         reinterpret_cast<const char*>(glGetString(GL_RENDERER)), nLin, rgb10 ? "RGB10_A2" : "RGBA8");

    std::shared_ptr<felgpu_meta> current;
    int dither = -1, pattern = -1, demo = -1, noGpu = 0, profile = -1;
    auto nextCheck = std::chrono::steady_clock::now();
    auto nextProfile = nextCheck;
    auto nextOverlay = nextCheck;
    std::vector<float> profMs; // composed frames since the last profile line
    int dumpLeft = PropInt(PROP_DUMP, 0); // frames to dump (every 24th composed one)
    uint64_t dumpCount = 0;
    while (!m_stop)
    {
      if (std::chrono::steady_clock::now() >= nextCheck)
      {
        nextCheck += std::chrono::seconds(1);
        const int pr = std::clamp(PropInt(PROP_PROFILE, 0), 0, 2);
        if (pr != profile)
        {
          profile = pr;
          felgpu_set_profile(fel, pr == 1); // 2: frame times only (no glFinish per pass)
          double ms[5];
          felgpu_get_profile(fel, ms, 1);
          profMs.clear();
          nextProfile = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        }
        if (profile && std::chrono::steady_clock::now() >= nextProfile)
        {
          nextProfile += std::chrono::seconds(5);
          double ms[5];
          const int n = felgpu_get_profile(fel, ms, 1);
          std::sort(profMs.begin(), profMs.end());
          const float p95 = profMs.empty() ? 0.0f : profMs[(profMs.size() - 1) * 95 / 100];
          const float mx = profMs.empty() ? 0.0f : profMs.back();
          const long over = std::count_if(profMs.begin(), profMs.end(), [](float v) { return v > 41.7f; });
          LOGI("profile %d frames: EL-V luma %.2f, EL-V chroma %.2f, chroma %.2f, luma+pack %.2f ms; "
               "total p95 %.1f max %.1f, %ld over 41.7 ms; mapping %s",
               n, ms[0], ms[1], ms[2], ms[3], p95, mx, over,
               !current ? "-" : (current->mapping[1][0] || current->mapping[2][0]) ? "MMR chroma"
                                                                                  : "polynomial");
          profMs.clear();
          LOGI("present: lead %.1f ms, %s", LeadNs() / 1e6, VsyncTracker::Get().TakeStats().c_str());
        }
        const int d = std::clamp(PropInt(PROP_DITHER, 1), 0, 2);
        if (d != dither)
        {
          dither = d;
          felgpu_set_dither(fel, d);
          LOGI("dither mode %d", d);
        }
        const int p = PropInt(PROP_PATTERN, 0) == 1 ? 1 : 0;
        if (p != pattern)
        {
          pattern = p;
          felgpu_set_pattern(fel, p);
        }
        // the player's menu (dvfp_demo) over dvfp_set_demo and debug.dvfp.demo
        const int menu = DemoFile();
        const int dm = menu >= 0 ? menu : m_demo || PropInt(PROP_DEMO, 0) == 1 ? 1 : 0;
        if (dm != demo)
        {
          demo = dm;
          felgpu_set_demo(fel, dm);
          for (int line = 0; line < 2 * FELGPU_OVERLAY_LINES; line++)
            felgpu_set_overlay(fel, line, "");
          // the state for the player's menu
          if (FILE* f = fopen(AppFile("dvfp_fel").c_str(), "w"))
          {
            fprintf(f, "demo=%d\n", dm);
            fclose(f);
          }
          LOGI("demo mode %d", dm);
        }
        noGpu = PropInt(PROP_NOGPU, 0) == 1;
      }

      dvfel_job2 job{};
      job.job.timeout_ms = 100;
      if (ioctl(dev, DVFEL_IOC_WAIT_JOB2, &job) < 0)
      {
        if (errno == ETIMEDOUT || errno == EINTR)
          continue;
        LOGE("DVFEL_IOC_WAIT_JOB2 failed: %s", strerror(errno));
        break;
      }

      dvfel_job_done done{};
      done.id = job.job.id;
      done.status = DVFEL_DONE_PASSTHROUGH;

      // where the composed frame goes
      const GLuint target = job.out < static_cast<uint32_t>(nLin) ? flin[job.out] : 0;

      ElFrame el;
      bool haveEl = false;
      int64_t pts = -1;
      std::shared_ptr<felgpu_meta> staleMeta;
      if (job.job.buf < GPU_BUFFERS && target && !noGpu)
      {
        pts = (job.job.flags & DVFEL_JOB_RPU_CRC) ? PtsForRpuCrc(job.rpu_crc) : -1;
        if (pts >= 0)
        {
          haveEl = WaitForFrame(pts, el);
        }
        else if (StaleMeta(job.rpu_crc, staleMeta))
        {
          m_stale++;
        }
        else
        {
          m_noCrc++;
          if (m_noCrcLogged < 10)
          {
            m_noCrcLogged++;
            std::lock_guard<std::mutex> lock(m_lock);
            std::string pending;
            char item[32];
            for (auto it = m_crcByPts.begin(); it != m_crcByPts.end() && pending.size() < 80; ++it)
            {
              snprintf(item, sizeof(item), " %lld:%08x", (long long)(it->first / 1000), it->second);
              pending += item;
            }
            LOGI("frame %u (rpu crc %08x, flags %#x) matches no packet (pending %zu:%s)", job.seq,
                 job.rpu_crc, job.job.flags, m_crcByPts.size(), pending.c_str());
          }
        }
      }

      if (haveEl)
      {
        const auto t0 = std::chrono::steady_clock::now();
        if (el.meta != current)
        {
          felgpu_set_meta(fel, el.meta.get());
          current = el.meta;
        }
        felgpu_set_el_tex(fel, tel[el.buf]);
        felgpu_set_active_area(fel, el.meta->l5[0] >= 0 ? el.meta->l5 : nullptr);
        felgpu_run(fel, tin[job.job.buf], target);
        glFinish();
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        // demo mode: the overlay text is drawn from the next frame, updated at
        // 4 Hz to stay readable
        felgpu_stats stats;
        if (demo == 1 && felgpu_get_stats(fel, &stats) && std::chrono::steady_clock::now() >= nextOverlay)
        {
          nextOverlay = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
          SetDemoOverlay(fel, stats, *el.meta);
        }
        {
          std::lock_guard<std::mutex> lock(m_lock);
          m_gpuMsSum += ms;
          m_gpuMsMax = std::max(m_gpuMsMax, ms);
        }
        if (m_gpuMs.size() < 1000000)
          m_gpuMs.push_back(ms);
        if (profile)
          profMs.push_back(ms);
        done.status = DVFEL_DONE_COMPOSED;
        m_composed++;
        if (dumpLeft > 0 && ++dumpCount % 24 == 0)
        {
          // test data for tools/felbench: input, EL, mapping and output of the frame
          dumpLeft--;
          const size_t bl = DVFEL_BUF_SIZE(m_width, m_height), elb = DVFEL_BUF_SIZE(m_elWidth, m_elHeight);
          const std::string base = DumpDir() + "/f" + std::to_string(dumpCount);
          const bool ok = DumpFd(base + "_bl.bin", reg.in_fd[job.job.buf], bl, size_t(m_width) * m_height * 4) &&
                          DumpFd(base + "_el.bin", m_elPoolFd[el.buf], elb, size_t(m_elWidth) * m_elHeight * 4) &&
                          DumpFd(base + "_out.bin", reg2.lin_fd[job.out], bl, size_t(m_width) * m_height * 4);
          FILE* mf = fopen((base + "_meta.bin").c_str(), "wb");
          if (mf)
          {
            fwrite(el.meta.get(), sizeof(felgpu_meta), 1, mf);
            fclose(mf);
          }
          LOGI("frame %llu dumped to %s_*.bin (%s), dither %d", (unsigned long long)dumpCount,
               base.c_str(), ok && mf ? "ok" : "FAILED", dither);
        }
      }
      else
      {
        // no EL (e.g. the leading pictures after a seek): the frame's own
        // mapping without the residual looks close to its neighbours, the
        // base layer as is would flash
        std::shared_ptr<felgpu_meta> meta = std::move(staleMeta);
        if (pts >= 0)
        {
          std::lock_guard<std::mutex> lock(m_lock);
          auto m = FindPts(m_metaByPts, pts);
          if (m != m_metaByPts.end())
            meta = m->second;
        }
        if (meta)
        {
          felgpu_meta mapping = *meta;
          mapping.use_el = 0;
          felgpu_set_meta(fel, &mapping);
          current = nullptr;
          felgpu_set_active_area(fel, mapping.l5[0] >= 0 ? mapping.l5 : nullptr);
          felgpu_run(fel, tin[job.job.buf], target);
          glFinish();
          done.status = DVFEL_DONE_COMPOSED;
          m_mappedOnly++;
        }
        m_passthrough++;
      }
      {
        std::lock_guard<std::mutex> lock(m_lock);
        ReleaseElFrame(el);
      }
      ioctl(dev, DVFEL_IOC_JOB_DONE, &done);
    }
  } while (false);

  if (dev >= 0)
  {
    ioctl(dev, DVFEL_IOC_UNREG_BUFS);
    close(dev);
  }
  if (fel)
    felgpu_destroy(fel);
  if (ctx != EGL_NO_CONTEXT)
  {
    glDeleteFramebuffers(DVFEL_MAX_OUT, flin);
    glDeleteTextures(GPU_BUFFERS, tin);
    glDeleteTextures(DVFEL_MAX_OUT, tlin);
    glDeleteTextures(EL_POOL, tel);
    for (int i = 0; i < nimg; i++)
      destroyImage(dpy, images[i]);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
  }
  for (int i = 0; i < GPU_BUFFERS; i++)
    if (reg.in_fd[i] >= 0)
      close(reg.in_fd[i]);
  for (int i = 0; i < DVFEL_MAX_OUT; i++)
    if (reg2.lin_fd[i] >= 0)
      close(reg2.lin_fd[i]);
  if (ion >= 0)
    close(ion);
  if (!announced)
    ready.set_value(false);
}

// ---------------------------------------------------------------------------
// C API

extern "C" {

void dvfp_set_log(dvfp_log_fn fn, void* opaque)
{
  std::lock_guard<std::mutex> lock(g_logLock);
  g_logFn = fn;
  g_logOpaque = opaque;
}

int dvfp_api_version(void)
{
  return DVFP_API_VERSION;
}

const char* dvfp_version(void)
{
  return DVFP_VERSION;
}

const char* dvfp_module_version(char* buf, size_t size)
{
  if (!buf || !size)
    return buf;
  const std::string v = ReadLine("/sys/module/dvfel/version");
  // the Zidoo firmware's module has no version file
  snprintf(buf, size, "%s", !v.empty() ? v.c_str() : IsZidoo() ? "aml_dvfel (Zidoo)" : "");
  return buf;
}

int dvfp_available(void)
{
#if DVFP_ZIDOO
  if (IsZidoo())
  {
    // the decoder's frames carry the MediaCodec presentation times only with
    // the usepts setting: on, or set for the playback (ZidooUsePtsAcquire)
    if (!ZidooUsePtsPossible())
      return 0;
    return access(ION_DEV, R_OK) == 0;
  }
#endif
  const std::string v = ReadLine("/sys/module/dvfel/version");
  // versions are dates (YYYY.MM.DD[.n]): compare as strings
  if (IsSc2()) // the Dolby Vision core composes: no GPU buffers (ION)
    return !v.empty() && v >= std::string(MIN_MODULE_SC2) && access(DVFEL_DEV, R_OK | W_OK) == 0;
  return !v.empty() && v >= std::string(MIN_MODULE) && access(DVFEL_DEV, R_OK | W_OK) == 0 &&
         access(ION_DEV, R_OK) == 0;
}

int dvfp_probe(const uint8_t* au, size_t size, struct dvfp_rpu_info* info)
{
  if (!au || !info)
    return -1;
  *info = {};
  ForEachNal(au, size, [&](const uint8_t* nal, size_t n) {
    if (n < 2)
      return;
    const int type = NalType(nal);
    if (type == 63)
      info->has_el = 1;
    if (type != 62 || info->has_rpu)
      return;
    DoviRpuOpaque* rpu = dovi_parse_unspec62_nalu(nal, n);
    const DoviRpuDataHeader* hdr = rpu ? dovi_rpu_get_header(rpu) : nullptr;
    if (hdr)
    {
      info->has_rpu = 1;
      info->profile = hdr->guessed_profile;
      if (hdr->el_type)
        info->el_type = !strcmp(hdr->el_type, "FEL") ? DVFP_EL_FEL
                        : !strcmp(hdr->el_type, "MEL") ? DVFP_EL_MEL
                                                       : DVFP_EL_NONE;
      dovi_rpu_free_header(hdr);
    }
    if (rpu)
      dovi_rpu_free(rpu);
  });
  return 0;
}

dvfp* dvfp_open(int width, int height, int mode)
{
  VsyncTracker::Get(); // the vsync period is known by the first frame
  if (mode != DVFP_MODE_CONVERT && mode != DVFP_MODE_FEL && mode != DVFP_MODE_HDR10PLUS)
    return nullptr;
  auto* h = new (std::nothrow) dvfp();
  if (!h)
    return nullptr;
  h->mode = mode;
  if (mode == DVFP_MODE_FEL)
  {
    if (!dvfp_available())
    {
      char v[32];
      LOGE("dvfel kernel module not usable (version '%s', need %s)", dvfp_module_version(v, sizeof(v)),
           MIN_MODULE);
      delete h;
      return nullptr;
    }
    if (!h->Start(width, height))
    {
      delete h;
      return nullptr;
    }
  }
  LOGI("dvfelplay %s opened, %s, %dx%d", DVFP_VERSION,
       mode == DVFP_MODE_FEL         ? "FEL composition"
       : mode == DVFP_MODE_HDR10PLUS ? "HDR10+ to profile 8.1"
                                     : "profile 8.1 conversion",
       width, height);
  return h;
}

int dvfp_probe_hdr10plus(const uint8_t* au, size_t size)
{
  if (!au)
    return 0;
  bool hdr10plus = false, rpu = false;
  hdr10plus::Static st;
  ForEachNal(au, size, [&](const uint8_t* nal, size_t n) {
    if (n < 2)
      return;
    const int type = NalType(nal);
    hdr10plus::Meta meta;
    if (type == 62)
      rpu = true;
    else if (type == 39 && !hdr10plus && hdr10plus::ParseSei(nal, n, st, meta))
      hdr10plus = true;
  });
  return hdr10plus && !rpu;
}

void dvfp_close(dvfp* h)
{
  if (h && h->mode == DVFP_MODE_HDR10PLUS)
    h->LogHdr10Plus();
  delete h;
}

int dvfp_mode(const dvfp* h)
{
  return h ? h->mode : -1;
}

int dvfp_filter(dvfp* h, const uint8_t* in, size_t size, const uint8_t** out, size_t* out_size)
{
  if (!h || !in || !out || !out_size)
  {
    if (out && out_size)
    {
      *out = in;
      *out_size = size;
    }
    return -1;
  }
  return h->Filter(in, size, out, out_size);
}

void dvfp_commit(dvfp* h, int64_t pts_us)
{
  if (h)
    h->Commit(pts_us);
}

void dvfp_drop(dvfp* h)
{
  if (h)
    h->Drop();
}

void dvfp_flush(dvfp* h)
{
  if (h)
    h->Flush();
}

int dvfp_restart_on_flush(const dvfp* h)
{
  return h && h->RestartOnFlush() ? 1 : 0;
}

void dvfp_get_stats(const dvfp* h, struct dvfp_stats* stats)
{
  if (!stats)
    return;
  if (!h)
  {
    *stats = {};
    return;
  }
  h->GetStats(*stats);
}

int64_t dvfp_snap_present_ns(int64_t desired_ns)
{
  return VsyncTracker::Get().Snap(desired_ns);
}

int64_t dvfp_present_lead_ns(const dvfp* h)
{
  return h ? h->LeadNs() : 0;
}

void dvfp_set_demo(dvfp* h, int on)
{
  if (h)
    h->SetDemo(on);
}

} // extern "C"
