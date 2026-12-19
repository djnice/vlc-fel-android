/*
 *  Copyright (C) 2026 djnice <djnice@freemail.hu>
 *  Copyright (C) 2026 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * dvfp_test - a minimal player for dvfelplay tests on the box: plays the
 * access units of an .au file (tools/mkau.py) without audio through the Dolby
 * Vision MediaCodec decoder into the activity window, as a player would:
 * dvfp_probe on the first access unit, dvfp_filter / dvfp_commit for each one.
 *
 * File: <external files dir>/test.au
 *   (/sdcard/Android/data/org.dvfel.dvfptest/files/test.au)
 * Switches (adb shell setprop, read at start):
 *   debug.dvfp.test.fel    0: profile 8.1 conversion only (default 1: FEL)
 *   debug.dvfp.test.loops  times the file is played (default 1); a flush
 *                          (seek) between the runs
 *   debug.dvfp.test.seek   n > 0: a flush and a jump of n seconds forward
 *                          every 10 s of playback
 *   debug.dvfp.test.codec  base layer decoder name (default: by type)
 * Log: adb logcat -s dvfp_test dvfelplay
 */

#include "dvfelplay.h"

#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/window.h>
#include <dlfcn.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>

#define TAG "dvfp_test"
#define LOG(...) test_log(TAG, __VA_ARGS__)

/*
 * debug.dvfp.test.log ip:port: the log lines (the library's too) also as UDP
 * datagrams there (a box whose logcat the tester cannot read)
 */
static int g_udp = -1;
static struct sockaddr_in g_udp_to;

static void udp_init(void)
{
  char v[PROP_VALUE_MAX] = {0};
  if (__system_property_get("debug.dvfp.test.log", v) <= 0)
    return;
  char* colon = strchr(v, ':');
  if (!colon)
    return;
  *colon = 0;
  memset(&g_udp_to, 0, sizeof(g_udp_to));
  g_udp_to.sin_family = AF_INET;
  g_udp_to.sin_port = htons((uint16_t)atoi(colon + 1));
  if (inet_pton(AF_INET, v, &g_udp_to.sin_addr) == 1)
    g_udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
}

static void udp_send(const char* tag, const char* msg)
{
  if (g_udp < 0)
    return;
  char line[640];
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int n = snprintf(line, sizeof(line), "%5ld.%03ld %s: %s\n", (long)ts.tv_sec, ts.tv_nsec / 1000000, tag, msg);
  sendto(g_udp, line, n > 0 && n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1, 0,
         (const struct sockaddr*)&g_udp_to, sizeof(g_udp_to));
}

__attribute__((format(printf, 2, 3))) static void test_log(const char* tag, const char* fmt, ...)
{
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  __android_log_write(ANDROID_LOG_INFO, tag, msg);
  udp_send(tag, msg);
}

static void lib_log(void* opaque, int level, const char* msg)
{
  (void)opaque;
  static const int prio[] = {ANDROID_LOG_DEBUG, ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR};
  __android_log_write(prio[level < 0 ? 0 : level > 3 ? 3 : level], "dvfelplay", msg);
  udp_send("dvfelplay", msg);
}

struct au
{
  uint32_t size, flags;
  int64_t pts;
  uint8_t* data;
};

static struct
{
  ANativeWindow* window;
  pthread_t thread;
  int running;
  volatile int stop;
  char path[512];
} g;

static int prop_int(const char* name, int fallback)
{
  char v[PROP_VALUE_MAX] = {0};
  if (__system_property_get(name, v) <= 0)
    return fallback;
  return atoi(v);
}

static int64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* the output side: renders each frame at its time on the monotonic clock */
struct out_ctx
{
  AMediaCodec* codec;
  volatile int stop;
  pthread_mutex_t lock;
  int64_t base_ns, base_pts; /* clock anchor, base_ns 0: set by the next frame */
  uint64_t rendered, late;
  int64_t hold_ns; /* debug.dvfp.test.hold_ms */
};

static void* out_thread(void* arg)
{
  struct out_ctx* o = arg;
  while (!o->stop)
  {
    AMediaCodecBufferInfo info;
    ssize_t i = AMediaCodec_dequeueOutputBuffer(o->codec, &info, 10000);
    if (i < 0)
    {
      if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
      {
        AMediaFormat* f = AMediaCodec_getOutputFormat(o->codec);
        LOG("output format %s", f ? AMediaFormat_toString(f) : "?");
        if (f)
          AMediaFormat_delete(f);
      }
      continue;
    }
    pthread_mutex_lock(&o->lock);
    if (!o->base_ns)
    {
      o->base_ns = now_ns() + 100000000LL;
      o->base_pts = info.presentationTimeUs;
    }
    const int64_t t = o->base_ns + (info.presentationTimeUs - o->base_pts) * 1000;
    pthread_mutex_unlock(&o->lock);
    /* debug.dvfp.test.hold_ms: the buffer held until that long before its
     * time, as a player that releases its pictures ahead does (VLC: 140 ms) */
    if (o->hold_ns > 0)
    {
      const int64_t until = t - o->hold_ns;
      while (!o->stop && now_ns() < until)
        usleep(2000);
    }
    if (t < now_ns() - 5000000LL)
    {
      AMediaCodec_releaseOutputBuffer(o->codec, i, 0);
      o->late++;
    }
    else
    {
      AMediaCodec_releaseOutputBufferAtTime(o->codec, i, t);
      o->rendered++;
    }
  }
  return NULL;
}

static int read_au(FILE* f, struct au* a)
{
  uint8_t h[16];
  if (fread(h, 1, 16, f) != 16)
    return 0;
  memcpy(&a->size, h, 4);
  memcpy(&a->flags, h + 4, 4);
  memcpy(&a->pts, h + 8, 8);
  a->data = realloc(a->data, a->size);
  return a->data && fread(a->data, 1, a->size, f) == a->size;
}

/* a seek: decoder flush, or (restart) stop, dvfp_flush, configure, start */
static void seek_flush(AMediaCodec* codec, AMediaFormat* fmt, dvfp* d, struct out_ctx* o, pthread_t* ot,
                       int restart)
{
  if (restart)
  {
    o->stop = 1;
    pthread_join(*ot, NULL);
    AMediaCodec_stop(codec);
    dvfp_flush(d);
    if (AMediaCodec_configure(codec, fmt, g.window, NULL, 0) != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK)
      LOG("decoder restart failed");
    o->stop = 0;
    pthread_create(ot, NULL, out_thread, o);
  }
  else
  {
    AMediaCodec_flush(codec);
    dvfp_flush(d);
  }
  pthread_mutex_lock(&o->lock);
  o->base_ns = 0;
  pthread_mutex_unlock(&o->lock);
}

/* the VPS/SPS/PPS in front of a key frame (Annex-B), for csd-0 */
static size_t param_sets(const struct au* a)
{
  size_t i = 0;
  while (i + 5 < a->size)
  {
    if (a->data[i] == 0 && a->data[i + 1] == 0 && a->data[i + 2] == 0 && a->data[i + 3] == 1)
    {
      const int type = (a->data[i + 4] >> 1) & 0x3f;
      if (type < 32 || type > 34)
        return i;
      i += 4;
    }
    else
      i++;
  }
  return 0;
}

/*
 * http://host:port/name: fetched (HTTP/1.0, Content-Length) into the app's
 * own directory as test.au, unless a file of that size is there already;
 * 0 on success
 */
static int fetch(const char* url, const char* dst)
{
  char host[64] = {0};
  int port = 80;
  const char* p = url + 7;
  const char* slash = strchr(p, '/');
  const char* colon = strchr(p, ':');
  if (!slash)
    return -1;
  if (colon && colon < slash)
  {
    snprintf(host, sizeof(host), "%.*s", (int)(colon - p), p);
    port = atoi(colon + 1);
  }
  else
  {
    snprintf(host, sizeof(host), "%.*s", (int)(slash - p), p);
  }
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
  if (inet_pton(AF_INET, host, &a.sin_addr) != 1)
    return -1;
  int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (s < 0 || connect(s, (struct sockaddr*)&a, sizeof(a)) < 0)
  {
    if (s >= 0)
      close(s);
    return -1;
  }
  char req[512];
  const int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", slash, host);
  if (write(s, req, (size_t)n) != n)
  {
    close(s);
    return -1;
  }
  /* the header up to the empty line, one byte at a time (small) */
  char hdr[2048];
  size_t h = 0;
  while (h + 1 < sizeof(hdr) && read(s, hdr + h, 1) == 1)
  {
    h++;
    if (h >= 4 && !memcmp(hdr + h - 4, "\r\n\r\n", 4))
      break;
  }
  hdr[h] = 0;
  const char* cl = strstr(hdr, "Content-Length:");
  const long long len = cl ? atoll(cl + 15) : -1;
  struct stat st;
  if (len > 0 && stat(dst, &st) == 0 && st.st_size == len)
  {
    close(s);
    LOG("%s: %lld bytes there already", dst, len);
    return 0;
  }
  char tmp[600];
  snprintf(tmp, sizeof(tmp), "%s.part", dst);
  FILE* out = fopen(tmp, "wb");
  long long got = 0;
  static char buf[1 << 16];
  ssize_t r;
  while (out && (r = read(s, buf, sizeof(buf))) > 0)
  {
    fwrite(buf, 1, (size_t)r, out);
    got += r;
  }
  close(s);
  if (!out)
    return -1;
  fclose(out);
  if (len >= 0 && got != len)
  {
    LOG("%s: %lld of %lld bytes", url, got, len);
    return -1;
  }
  LOG("%s: %lld bytes fetched", url, got);
  return rename(tmp, dst);
}

static void play(void)
{
  udp_init();
  if (g_udp >= 0)
    dvfp_set_log(lib_log, NULL);
  /* debug.dvfp.test.file: another file, or http://... fetched into the app's directory */
  char file[PROP_VALUE_MAX] = {0};
  if (__system_property_get("debug.dvfp.test.file", file) > 0)
  {
    if (!strncmp(file, "http://", 7))
    {
      char dst[512];
      snprintf(dst, sizeof(dst), "%s", g.path);
      if (fetch(file, dst) != 0)
        LOG("cannot fetch %s", file);
    }
    else
    {
      snprintf(g.path, sizeof(g.path), "%s", file);
    }
  }
  FILE* f = fopen(g.path, "rb");
  if (!f)
  {
    LOG("cannot open %s", g.path);
    return;
  }
  uint8_t hdr[24];
  uint32_t w = 0, h = 0, num = 0, den = 0;
  if (fread(hdr, 1, 24, f) != 24 || memcmp(hdr, "DVAU", 4))
  {
    LOG("%s: not an .au file", g.path);
    fclose(f);
    return;
  }
  memcpy(&w, hdr + 8, 4);
  memcpy(&h, hdr + 12, 4);
  memcpy(&num, hdr + 16, 4);
  memcpy(&den, hdr + 20, 4);
  const long data_start = ftell(f);

  struct au a = {0};
  if (!read_au(f, &a))
  {
    LOG("no access unit");
    fclose(f);
    return;
  }

  char ver[32];
  struct dvfp_rpu_info ri;
  dvfp_probe(a.data, a.size, &ri);
  const int want_fel = prop_int("debug.dvfp.test.fel", 1);
  const int loops = prop_int("debug.dvfp.test.loops", 1);
  const int seek = prop_int("debug.dvfp.test.seek", 0);
  LOG("%s: %ux%u %u/%u fps; RPU %d profile %d el_type %d el %d; module '%s', available %d",
      g.path, w, h, num, den, ri.has_rpu, ri.profile, ri.el_type, ri.has_el,
      dvfp_module_version(ver, sizeof(ver)), dvfp_available());

  const int fel = want_fel && ri.profile == 7 && ri.el_type == DVFP_EL_FEL && dvfp_available();
  dvfp* d = ri.profile == 7 ? dvfp_open(w, h, fel ? DVFP_MODE_FEL : DVFP_MODE_CONVERT) : NULL;
  if (fel && !d)
    d = dvfp_open(w, h, DVFP_MODE_CONVERT);
  LOG("dvfelplay %s: %s", dvfp_version(),
      !d ? "not used" : dvfp_mode(d) == DVFP_MODE_FEL ? "FEL composition" : "8.1 conversion");

  /* the base layer decoder */
  char codec_name[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.dvfp.test.codec", codec_name);
  const char* mime = ri.has_rpu ? "video/dolby-vision" : "video/hevc";
  AMediaCodec* codec = codec_name[0] ? AMediaCodec_createCodecByName(codec_name)
                                     : AMediaCodec_createDecoderByType(mime);
  AMediaFormat* fmt = AMediaFormat_new();
  AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, (int32_t)w);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)h);
  const size_t ps = param_sets(&a);
  if (ps)
    AMediaFormat_setBuffer(fmt, "csd-0", a.data, ps);
  if (!codec || AMediaCodec_configure(codec, fmt, g.window, NULL, 0) != AMEDIA_OK ||
      AMediaCodec_start(codec) != AMEDIA_OK)
  {
    LOG("cannot start the decoder (%s %s)", mime, codec_name);
    AMediaFormat_delete(fmt);
    if (codec)
      AMediaCodec_delete(codec);
    dvfp_close(d);
    free(a.data);
    fclose(f);
    return;
  }
  /* kept for restarts (debug.dvfp.test.restart) */
  /* API 28 */
  media_status_t (*get_name)(AMediaCodec*, char**) =
      (media_status_t(*)(AMediaCodec*, char**))dlsym(RTLD_DEFAULT, "AMediaCodec_getName");
  void (*release_name)(AMediaCodec*, char*) =
      (void (*)(AMediaCodec*, char*))dlsym(RTLD_DEFAULT, "AMediaCodec_releaseName");
  char* name = NULL;
  if (get_name && release_name && get_name(codec, &name) == AMEDIA_OK && name)
  {
    LOG("base layer decoder %s (%s)", name, mime);
    release_name(codec, name);
  }

  struct out_ctx o = {.codec = codec, .hold_ns = prop_int("debug.dvfp.test.hold_ms", 0) * 1000000LL};
  pthread_mutex_init(&o.lock, NULL);
  pthread_t ot;
  pthread_create(&ot, NULL, out_thread, &o);
  /*
   * debug.dvfp.test.restart 1: a seek stops the decoder, flushes dvfelplay
   * and configures and starts the decoder again (a new decoder, as a seek
   * needs it with the Zidoo kernel module), instead of a decoder flush
   */
  const int restart = prop_int("debug.dvfp.test.restart", 0);

  uint64_t queued = 0;
  int have = 1;
  int64_t first_pts = a.pts, next_seek = a.pts + 10000000LL;
  for (int loop = 0; loop < loops && !g.stop; loop++)
  {
    if (loop)
    {
      /* a seek back to the start */
      fseek(f, data_start, SEEK_SET);
      have = read_au(f, &a);
      seek_flush(codec, fmt, d, &o, &ot, restart);
      next_seek = a.pts + 10000000LL;
      LOG("loop %d: %s, from the start", loop + 1, restart ? "decoder restart" : "flush");
    }
    for (; have && !g.stop; have = read_au(f, &a))
    {
      if (seek > 0 && a.pts >= next_seek)
      {
        /* forward to the first key frame n seconds later */
        const int64_t target = a.pts + seek * 1000000LL;
        while ((have = read_au(f, &a)) && !(a.flags & 1 && a.pts >= target))
          ;
        if (!have)
          break;
        seek_flush(codec, fmt, d, &o, &ot, restart);
        next_seek = a.pts + 10000000LL;
        LOG("seek: %s, on at %.3f s", restart ? "decoder restart" : "flush", (a.pts - first_pts) / 1e6);
      }
      const uint8_t* p = a.data;
      size_t n = a.size;
      if (d)
        dvfp_filter(d, a.data, a.size, &p, &n);
      ssize_t idx;
      while ((idx = AMediaCodec_dequeueInputBuffer(codec, 10000)) < 0 && !g.stop)
        ;
      if (idx < 0)
        break;
      size_t cap = 0;
      uint8_t* buf = AMediaCodec_getInputBuffer(codec, idx, &cap);
      if (!buf || n > cap)
      {
        LOG("input buffer too small (%zu > %zu)", n, cap);
        AMediaCodec_queueInputBuffer(codec, idx, 0, 0, a.pts, 0);
        dvfp_drop(d);
        continue;
      }
      memcpy(buf, p, n);
      if (AMediaCodec_queueInputBuffer(codec, idx, 0, n, a.pts, 0) == AMEDIA_OK)
      {
        dvfp_commit(d, a.pts);
        queued++;
      }
      else
        dvfp_drop(d);
    }
    have = 0;
    /* the last frames */
    for (int i = 0; i < 30 && !g.stop; i++)
      usleep(100000);
  }

  o.stop = 1;
  pthread_join(ot, NULL);
  struct dvfp_stats s;
  dvfp_get_stats(d, &s);
  LOG("done: %llu queued, %llu rendered, %llu late; composed %llu, mapped only %llu, without EL %llu "
      "(no wait %llu), EL in %llu out %llu decoded %llu overflow %llu, no CRC match %llu, stale %llu, "
      "gpu avg %.1f max %.1f ms",
      (unsigned long long)queued, (unsigned long long)o.rendered, (unsigned long long)o.late,
      (unsigned long long)s.composed, (unsigned long long)s.mapped_only,
      (unsigned long long)s.passthrough, (unsigned long long)s.no_el_skipped,
      (unsigned long long)s.el_inputs, (unsigned long long)s.el_outputs,
      (unsigned long long)s.el_decoded, (unsigned long long)s.el_overflow,
      (unsigned long long)s.no_crc_match, (unsigned long long)s.stale, s.gpu_ms_avg, s.gpu_ms_max);
  AMediaCodec_stop(codec);
  AMediaCodec_delete(codec);
  AMediaFormat_delete(fmt);
  dvfp_close(d);
  free(a.data);
  fclose(f);
}

static void* play_thread(void* arg)
{
  (void)arg;
  play();
  return NULL;
}

static void on_window_created(ANativeActivity* act, ANativeWindow* window)
{
  (void)act;
  if (g.running)
    return;
  ANativeWindow_acquire(window);
  g.window = window;
  g.stop = 0;
  g.running = 1;
  pthread_create(&g.thread, NULL, play_thread, NULL);
}

static void on_window_destroyed(ANativeActivity* act, ANativeWindow* window)
{
  (void)act;
  (void)window;
  if (!g.running)
    return;
  g.stop = 1;
  pthread_join(g.thread, NULL);
  g.running = 0;
  ANativeWindow_release(g.window);
  g.window = NULL;
}

void ANativeActivity_onCreate(ANativeActivity* act, void* saved, size_t size)
{
  (void)saved;
  (void)size;
  act->callbacks->onNativeWindowCreated = on_window_created;
  act->callbacks->onNativeWindowDestroyed = on_window_destroyed;
  ANativeActivity_setWindowFlags(act, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
  snprintf(g.path, sizeof(g.path), "%s/test.au",
           act->externalDataPath ? act->externalDataPath : "/sdcard");
}
