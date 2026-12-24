// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 djnice <djnice@freemail.hu>
/*
 * Installation of the dvfel kernel module bundled with this library
 * (dvfp_module_install): the module is loaded with root (su) and installed
 * into the Dune HD firmware's config directory together with a boot script,
 * which the firmware runs as root at every boot (R24: binit.sh, R22: the
 * /system/xbin/dunehd/init service itself). A newer module is never
 * replaced by an older one. A firmware that brings the module itself (Dune
 * HD r25 on: the plugin s928x_dvfel) keeps it: nothing is installed there.
 * The video processor (dynamic tone mapping and the rest, a module of its own
 * since 2026.12.20.1: dvfel_vp) is loaded beside the FEL module, the
 * firmware's too, after the user allowed it once (VpStep).
 * On an Amlogic SC2 (S905X4) the SC2 module is installed instead (another
 * kernel, composition by the Dolby Vision core).
 */

#include "dvfelplay.h"

#include "dvfel_sc2_uapi.h"
#include "dvfel_uapi.h"
#include "dvfel_vp_version.h"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include <android/log.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#ifdef DVFP_HAVE_KO
// the module (module_blob.S)
extern "C" const unsigned char dvfp_ko_start[], dvfp_ko_end[];
#endif
#ifdef DVFP_HAVE_KO_SC2
// the SC2 module (module_blob_sc2.S)
extern "C" const unsigned char dvfp_ko_sc2_start[], dvfp_ko_sc2_end[];
#endif
#ifdef DVFP_HAVE_VP_KO
// the video processor module dvfel_vp (module_blob_vp.S)
extern "C" const unsigned char dvfp_vp_ko_start[], dvfp_vp_ko_end[];
#endif

namespace
{
bool IsSc2()
{
  static const bool sc2 = [] {
    char v[PROP_VALUE_MAX] = {};
    return __system_property_get("ro.board.platform", v) > 0 && !strcmp(v, "sc2");
  }();
  return sc2;
}

// the bundled module of this SoC: its version, its image (nullptr: none)
const char* BundledVersion()
{
  return IsSc2() ? DVFEL_SC2_VERSION : DVFEL_VERSION;
}

const unsigned char* BundledKo(size_t& size)
{
  size = 0;
#ifdef DVFP_HAVE_KO_SC2
  if (IsSc2())
  {
    size = dvfp_ko_sc2_end - dvfp_ko_sc2_start;
    return dvfp_ko_sc2_start;
  }
#endif
#ifdef DVFP_HAVE_KO
  if (!IsSc2())
  {
    size = dvfp_ko_end - dvfp_ko_start;
    return dvfp_ko_start;
  }
#endif
  return nullptr;
}

// the bundled video processor module (S928X only; nullptr: none in this build)
const unsigned char* BundledVp(size_t& size)
{
  size = 0;
#ifdef DVFP_HAVE_VP_KO
  if (!IsSc2())
  {
    size = dvfp_vp_ko_end - dvfp_vp_ko_start;
    return dvfp_vp_ko_start;
  }
#endif
  return nullptr;
}
constexpr const char* DVFEL_DEV = "/dev/dvfel";
constexpr const char* VP_DEV = "/dev/dvfel_vp";
// the Dune firmware's switch for su (its sud daemon): "" (default) or "1" on
constexpr const char* ROOT_PROP = "persist.vendor.root_access";

// run as root: $1 = the module to install. One module build for all firmware
// versions: their kernel only warns about symbol CRC mismatches ("disagrees
// about version of symbol") and loads it anyway; the warnings go to the log.
constexpr const char* INSTALL_SCRIPT = R"SH(#!/system/bin/sh
KO="$1"
FSP=$(sed -n 's/^FSP=//p' /system/xbin/dunehd/init 2>/dev/null | head -1)
[ -n "$FSP" ] || FSP=/data/data/com.dunehd.app
grep -qs 'config/boot' /system/dunehd/firmware/scripts/binit.sh /system/xbin/dunehd/init ||
  { echo "no Dune HD firmware boot hook (binit.sh, dunehd/init)"; exit 2; }
D=$FSP/config
[ -d "$D" ] || { echo "$D missing"; exit 2; }
echo "firmware $(grep -h firmware_version "$D/last_fw_info.txt" 2>/dev/null), $(getprop ro.product.model), kernel $(uname -r)"
mkdir -p "$D/dvfel" "$D/boot" && chmod 755 "$D/dvfel" "$D/boot" || exit 3
INST="$D/dvfel/dvfel.ko"

# an older module: replaced (not in use while no player plays FEL)
if [ -d /sys/module/dvfel ]; then
  rmmod dvfel || { echo "the loaded module is in use, try again after a reboot"; exit 4; }
fi
b=$(dmesg | grep -c 'dvfel: disagrees about version')
if ! insmod "$KO"; then
  echo "insmod failed:"
  dmesg | grep -i dvfel | tail -3
  [ -f "$INST" ] && insmod "$INST" 2>/dev/null && echo "the installed module is loaded again"
  exit 5
fi
a=$(dmesg | grep -c 'dvfel: disagrees about version')
if [ "$a" -gt "$b" ]; then
  echo "note: symbol versions differ from the build firmware (loaded anyway):"
  dmesg | grep 'dvfel: disagrees about version' | tail -n $((a - b)) | head -10
fi
if ! cmp -s "$KO" "$INST"; then
  cp "$KO" "$INST.tmp" && chmod 644 "$INST.tmp" && mv "$INST.tmp" "$INST" || exit 6
  echo "module installed to $INST"
fi

FC=/sys/module/amvdec_h265_fb_v4l/parameters/decode_timeout_back_fast_check
cat > "$D/boot/dvfel.sh.tmp" <<EOS
#!/system/bin/sh
# Amlogic H.265 decoder: no back-end fast check. When it times out (8-12 ms
# without progress) and the back-end IRQ arrives anyway, vh265_back_irq_cb+0x114
# reads NULL+0xf8 and the kernel panics. The regular 200 ms back-end timeout
# still applies.
[ -f $FC ] && echo 0 > $FC
# Dolby Vision FEL composition kernel module (dvfel)
insmod $INST || exit 1
# ueventd creates the device node asynchronously
i=0
while [ ! -e /dev/dvfel ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i + 1)); done
chmod 666 /dev/dvfel
EOS
if cmp -s "$D/boot/dvfel.sh.tmp" "$D/boot/dvfel.sh"; then
  rm -f "$D/boot/dvfel.sh.tmp"
else
  mv "$D/boot/dvfel.sh.tmp" "$D/boot/dvfel.sh" && echo "boot script installed"
fi
chmod 755 "$D/boot/dvfel.sh"
[ -f $FC ] && echo 0 > $FC && echo "H.265 back-end fast check off"
i=0
while [ ! -e /dev/dvfel ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
chmod 666 /dev/dvfel || exit 7
echo "dvfel $(cat /sys/module/dvfel/version 2>/dev/null) ready"
)SH";

/*
 * run as root: $1 = the video processor module (dvfel_vp), loaded beside the
 * FEL module; $2 = "persist": installed with a boot script of its own as well
 * (R24 / R22: the firmware runs config/boot at every boot); without it loaded
 * until the next boot (r25: the plugins' boot removes ours; the app loads it
 * again at its start). A dvfel with the video processor built in (2026.12.13.1
 * .. 2026.12.18.x) serves instead: nothing loaded.
 */
constexpr const char* VP_SCRIPT = R"SH(#!/system/bin/sh
KO="$1"
if [ -e /sys/module/dvfel/parameters/dtm_on ]; then
  echo "dvfel $(cat /sys/module/dvfel/version) has the video processor built in: dvfel_vp not loaded"
  exit 0
fi
echo "dvfel_vp loaded: $(cat /sys/module/dvfel_vp/version 2>/dev/null), bundled $(strings "$KO" 2>/dev/null | sed -n 's/^version=//p' | head -1)"
if [ -d /sys/module/dvfel_vp ]; then
  rmmod dvfel_vp || { echo "the loaded video processor is in use, try again after a reboot"; exit 4; }
fi
if ! insmod "$KO"; then
  echo "insmod failed:"
  dmesg | grep -i dvfel_vp | tail -3
  exit 5
fi
i=0
while [ ! -e /dev/dvfel_vp ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
chmod 666 /dev/dvfel_vp || exit 7
if [ "$2" = persist ]; then
  FSP=$(sed -n 's/^FSP=//p' /system/xbin/dunehd/init 2>/dev/null | head -1)
  [ -n "$FSP" ] || FSP=/data/data/com.dunehd.app
  D=$FSP/config
  mkdir -p "$D/dvfel" "$D/boot" && chmod 755 "$D/dvfel" "$D/boot" || exit 3
  INST="$D/dvfel/dvfel_vp.ko"
  cmp -s "$KO" "$INST" || { cp "$KO" "$INST.tmp" && chmod 644 "$INST.tmp" && mv "$INST.tmp" "$INST" || exit 6; }
  cat > "$D/boot/dvfel_vp.sh" <<EOS
#!/system/bin/sh
# the video processor module (dvfel_vp: tone mapping, scene colour, black bars), beside dvfel
[ -e /sys/module/dvfel/parameters/dtm_on ] && exit 0
insmod $INST || exit 1
i=0
while [ ! -e /dev/dvfel_vp ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i + 1)); done
chmod 666 /dev/dvfel_vp
EOS
  chmod 755 "$D/boot/dvfel_vp.sh"
  echo "installed to $INST with its boot script"
fi
echo "dvfel_vp $(cat /sys/module/dvfel_vp/version 2>/dev/null) ready"
)SH";

void Log(int prio, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void Log(int prio, const char* fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  __android_log_vprint(prio, "dvfelplay", fmt, ap);
  va_end(ap);
}

// runs a shell command; its output lines to the log when tag is set
int Run(const std::string& cmd, const char* tag = nullptr, std::string* out = nullptr)
{
  FILE* p = popen((cmd + " 2>&1").c_str(), "r");
  if (!p)
    return -1;
  char line[256];
  while (fgets(line, sizeof(line), p))
  {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
      s.pop_back();
    if (tag)
      Log(ANDROID_LOG_INFO, "%s: %s", tag, s.c_str());
    if (out)
      *out += s;
  }
  return pclose(p);
}

bool SuWorks()
{
  return Run("timeout 10 su -c true") == 0;
}

std::string ReadLine(const std::string& path)
{
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}

/*
 * The Dune HD firmware brings the module itself (r25 on) as the plugin
 * s928x_dvfel: at every boot it removes our boot script and loads its own
 * module, unloading any other version. Its module is used as it is, of any
 * version: what the player's newer features need is the video processor,
 * a module of its own loaded beside it (VpStep). (2026.12.18.1 .. 2026.12.19.1
 * replaced the firmware's module by the bundled one instead.)
 */
constexpr const char* FW_PLUGIN = "/system/dunehd/firmware_ext/plugins/s928x_dvfel/dune_plugin.xml";

bool FirmwareModule()
{
  return !IsSc2() && access(FW_PLUGIN, F_OK) == 0;
}

/*
 * The bundled modules are built for the Dune HD kernels, and the installer
 * needs the Dune HD firmware's boot hook (R24 on: /system/dunehd, R22:
 * /system/xbin/dunehd). Another firmware (an Android 14 port with a 5.15
 * kernel, djnice/vlc-fel-android#9) loads a dvfel module built for its own
 * kernel: that one is used as it is, and nothing is offered there.
 */
bool DuneFirmware()
{
  return access("/system/dunehd", F_OK) == 0 || access("/system/xbin/dunehd", F_OK) == 0;
}

// a Zidoo firmware (Z9X 8K) with its own module (aml_dvfel, no version file):
// used as it is, without root
bool ZidooModule()
{
#if DVFP_ZIDOO
  return access("/sys/module/aml_dvfel", F_OK) == 0 && access(DVFEL_DEV, R_OK | W_OK) == 0;
#else
  return false; // a build without the Zidoo branch (the Dune HD plugin)
#endif
}

// the bundled module or a newer one (the firmware's: any) is loaded and usable
bool Ready()
{
  if (ZidooModule())
    return true;
  const std::string loaded = ReadLine("/sys/module/dvfel/version");
  if (loaded.empty() || access(DVFEL_DEV, R_OK | W_OK) != 0)
    return false;
  // versions are dates (YYYY.MM.DD[.n]): compare as strings; the library
  // checks its own minimum (dvfp_available)
  return !DuneFirmware() || loaded >= std::string(BundledVersion());
}

// a module is loaded and usable, whatever its version (the firmware's older one)
bool Usable()
{
  return !ReadLine("/sys/module/dvfel/version").empty() && access(DVFEL_DEV, R_OK | W_OK) == 0;
}

// the app's private directory: /data/data/<package>/files
std::string AppDir()
{
  std::string pkg = ReadLine("/proc/self/cmdline");
  pkg = pkg.c_str(); // up to the first NUL
  const size_t colon = pkg.find(':'); // a process of the app (pkg:name)
  if (colon != std::string::npos)
    pkg.resize(colon);
  if (pkg.empty() || pkg.find('/') != std::string::npos)
    return "";
  const std::string dir = "/data/data/" + pkg + "/files";
  mkdir(dir.c_str(), 0700);
  return access(dir.c_str(), W_OK) == 0 ? dir : "";
}

/*
 * The video processor's question: what the bundled module brings beside the loaded one ([loaded]: its version, ""
 * none; the module versions that brought each), and what allowing it means ([persist]: installed for good, R24)
 */
std::string VpQuestion(const std::string& loaded, bool persist)
{
  static const struct
  {
    const char* since;
    const char* what;
  } features[] = {
      {"2026.12.13.1", "dynamic tone mapping of HDR10 films, measured scene by scene, to SDR"},
      {"2026.12.13.3", "the same tone mapping with an HDR10 output, for an HDR TV or projector"},
      {"2026.12.13.6", "HDR10+ films tone mapped the same way"},
      {"2026.12.14.2", "subtitles in the scene's colour and brightness"},
      {"2026.12.14.4", "the black bars followed live, for the picture size and scope screens"},
      {"2026.12.14.5", "an automatic black level"},
      {"2026.12.18.2", "Dolby Vision films tone mapped to SDR or HDR10, keeping their FEL and RPU"},
  };
  std::string list;
  for (const auto& f : features)
    if (loaded < f.since)
      list += std::string("\n• ") + f.what;
  // (a fix, not a feature: told only over a module that has the fault)
  if (!loaded.empty() && loaded >= "2026.12.18.2" && loaded < "2026.12.24.1")
    list += "\n• Dolby Vision films with tone mapping: correct blacks, shadows and highlights";
  return std::string("This app's video processor needs its own kernel module (dvfel_vp ") + DVFEL_VP_VERSION +
         (loaded.empty() ? std::string("") : ", in place of the loaded " + loaded) + "), loaded beside the Dolby Vision "
         "FEL module:" + (list.empty() ? std::string("\n• its fixes since then") : list) +
         (persist ? "\n\nIt is installed once, with root access switched on for a moment and off again."
                  : "\n\nIt is loaded at the first start after each restart of the player: root access is switched on "
                    "for a moment and off again, without asking again.") +
         " Without it Dolby Vision FEL plays as before, the video processor is off. Allow it?";
}

void SetMsg(char* msg, size_t size, const char* text)
{
  if (msg && size)
    snprintf(msg, size, "%s", text);
}

/*
 * The video processor module (dvfel_vp) beside a usable FEL module, on a Dune HD S928X firmware: loaded when it is
 * missing or older than the bundled one, after the user allowed it once ("<bundled> over <loaded or none>": an answer
 * is for that pair only); [persist]: installed with a boot script (R24 / R22), else until the next boot (r25: the app
 * loads it again at its start, files/dvfel_vp_allowed). [allowed]: the user's yes to the FEL module's installation
 * just now covers it. Once per process; its outcome only logged - Dolby Vision FEL plays either way
 */
void VpStep(const std::string& d, dvfp_ask_fn ask, void* opaque, bool persist, bool allowed = false)
{
  static int vresult = 1; // > 0: not tried in this process
  size_t koSize = 0;
  const unsigned char* koData = BundledVp(koSize);
  if (vresult <= 0 || !koData || !koSize || IsSc2() || !DuneFirmware() || ZidooModule() || d.empty())
    return;
  if (access("/sys/module/dvfel/parameters/dtm_on", F_OK) == 0)
  {
    Log(ANDROID_LOG_INFO, "dvfel %s has the video processor built in: dvfel_vp not loaded",
        ReadLine("/sys/module/dvfel/version").c_str());
    vresult = DVFP_MODULE_READY;
    return;
  }
  const std::string loaded = ReadLine("/sys/module/dvfel_vp/version");
  if (!loaded.empty() && loaded >= std::string(DVFEL_VP_VERSION) && access(VP_DEV, R_OK | W_OK) == 0)
  {
    Log(ANDROID_LOG_INFO, "video processor dvfel_vp %s loaded", loaded.c_str());
    vresult = DVFP_MODULE_READY;
    return;
  }
  const std::string key = std::string(DVFEL_VP_VERSION) + " over " + (loaded.empty() ? "none" : loaded),
                    ko = d + "/dvfel_vp.ko", script = d + "/dvfel_vp_load.sh", declinedF = d + "/dvfel_vp_declined",
                    allowedF = d + "/dvfel_vp_allowed";
  // (only once allowed: the app loads what is there at its start after a boot, a module declined was loaded then)
  const auto writeFiles = [&]() {
    std::ofstream f(ko, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(koData), static_cast<std::streamsize>(koSize));
    std::ofstream sc(script, std::ios::trunc);
    sc << VP_SCRIPT;
    f.close();
    sc.close();
    if (f && sc)
      return true;
    Log(ANDROID_LOG_WARN, "video processor: cannot write its files");
    vresult = DVFP_MODULE_FAILED;
    return false;
  };
  if (access("/system/bin/su", X_OK) != 0 && access("/system/xbin/su", X_OK) != 0)
  {
    Log(ANDROID_LOG_WARN, "video processor: no su, dvfel_vp not loaded");
    vresult = DVFP_MODULE_NO_ROOT;
    return;
  }
  std::string previous;
  bool switched = false;
  if (!SuWorks())
  {
    if (!allowed && ReadLine(declinedF) == key)
    {
      Log(ANDROID_LOG_INFO, "video processor: dvfel_vp %s declined earlier", key.c_str());
      vresult = DVFP_MODULE_DECLINED;
      return;
    }
    // (allowed over an older one: also with none loaded, as after the next boot on r25)
    const std::string before = ReadLine(allowedF);
    const bool yes = allowed || before == key ||
                     (loaded.empty() && before.rfind(std::string(DVFEL_VP_VERSION) + " over ", 0) == 0) ||
                     (ask && ask(opaque, "Video processor", VpQuestion(loaded, persist).c_str()) > 0);
    if (!yes)
    {
      std::ofstream(declinedF, std::ios::trunc) << key << '\n';
      Log(ANDROID_LOG_INFO, "video processor: dvfel_vp declined");
      vresult = DVFP_MODULE_DECLINED;
      return;
    }
    if (!writeFiles())
      return;
    std::ofstream(allowedF, std::ios::trunc) << key << '\n';
    Run(std::string("getprop ") + ROOT_PROP, nullptr, &previous);
    Run(std::string("setprop ") + ROOT_PROP + " 1", "root access");
    switched = true;
    bool ok = false;
    for (int i = 0; i < 20 && !ok; i++)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      ok = SuWorks();
    }
    if (!ok)
    {
      Run(std::string("setprop ") + ROOT_PROP + " '" + previous + "'", "root access");
      Log(ANDROID_LOG_WARN, "video processor: root access could not be switched on");
      vresult = DVFP_MODULE_NO_ROOT;
      return;
    }
  }
  else
  {
    if (!writeFiles())
      return;
    std::ofstream(allowedF, std::ios::trunc) << key << '\n';
  }
  const int rc = Run("timeout 60 su -c 'sh " + script + " " + ko + (persist ? " persist" : "") + "'", "video processor");
  if (switched)
  {
    Run(std::string("setprop ") + ROOT_PROP + " '" + previous + "'", "root access");
    Log(ANDROID_LOG_INFO, "root access restored to '%s'", previous.c_str());
  }
  const std::string now = ReadLine("/sys/module/dvfel_vp/version");
  if (now >= std::string(DVFEL_VP_VERSION) && access(VP_DEV, R_OK | W_OK) == 0)
  {
    unlink(declinedF.c_str());
    Log(ANDROID_LOG_INFO, "video processor dvfel_vp %s loaded%s", now.c_str(), persist ? " and installed" : " until the next boot");
    vresult = DVFP_MODULE_INSTALLED;
  }
  else
  {
    Log(ANDROID_LOG_WARN, "video processor: dvfel_vp not loaded (status %d)", rc);
    vresult = DVFP_MODULE_FAILED;
  }
}
} // namespace

extern "C" {

int dvfp_module_install(const char* dir, dvfp_ask_fn ask, void* opaque, char* msg, size_t msg_size)
{
  static std::mutex lock;
  static int result = 1; // > 0: not tried in this process
  static bool fw_logged = false;
  std::lock_guard<std::mutex> l(lock);

  SetMsg(msg, msg_size, "");
  const std::string d = dir && *dir ? std::string(dir) : AppDir();
  // (r25: the firmware's FEL module of any version, the video processor beside it)
  if (FirmwareModule() && !ZidooModule())
  {
    if (!Usable())
    {
      Log(ANDROID_LOG_WARN, "the firmware's plugin s928x_dvfel provides the kernel module, "
                            "but none is usable: not installed here");
      SetMsg(msg, msg_size, "the kernel module of the firmware (plugin S928X DV FEL) is not loaded");
      return DVFP_MODULE_FAILED;
    }
    if (!fw_logged)
    {
      Log(ANDROID_LOG_INFO, "kernel module %s loaded (firmware with the plugin s928x_dvfel)",
          ReadLine("/sys/module/dvfel/version").c_str());
      fw_logged = true;
    }
    VpStep(d, ask, opaque, false);
    return DVFP_MODULE_READY;
  }
  if (Ready())
  {
    if (ZidooModule() && !fw_logged)
    {
      Log(ANDROID_LOG_INFO, "the Zidoo firmware's kernel module (aml_dvfel): nothing to install");
      fw_logged = true;
    }
    VpStep(d, ask, opaque, true);
    return DVFP_MODULE_READY;
  }
  if (!DuneFirmware())
  {
    if (!fw_logged)
    {
      Log(ANDROID_LOG_INFO, "not a Dune HD firmware: no dvfel module loaded, and the bundled one "
                            "is for the Dune HD kernels: not installed");
      fw_logged = true;
    }
    SetMsg(msg, msg_size, "not a Dune HD firmware: the bundled kernel module is not installed");
    return DVFP_MODULE_DECLINED;
  }
  size_t koSize = 0;
  const unsigned char* koData = BundledKo(koSize);
  if (!koData || !koSize)
  {
    SetMsg(msg, msg_size, "no kernel module for this player in this build");
    return DVFP_MODULE_FAILED;
  }
  const char* version = BundledVersion();
  if (result <= 0)
  {
    // once per process
    SetMsg(msg, msg_size, result == DVFP_MODULE_DECLINED ? "installation declined"
                                                         : "installation failed (see the log)");
    return result;
  }
  if (d.empty())
  {
    SetMsg(msg, msg_size, "no app directory for the installation");
    return result = DVFP_MODULE_FAILED;
  }
  const std::string ko = d + "/dvfel.ko", script = d + "/dvfel_install.sh", declined = d + "/dvfel_root_declined";
  {
    std::ofstream f(ko, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(koData), static_cast<std::streamsize>(koSize));
    std::ofstream s(script, std::ios::trunc);
    s << INSTALL_SCRIPT;
    if (!f || !s)
    {
      SetMsg(msg, msg_size, "cannot write the installation files");
      return result = DVFP_MODULE_FAILED;
    }
  }
  if (access("/system/bin/su", X_OK) != 0 && access("/system/xbin/su", X_OK) != 0)
  {
    Log(ANDROID_LOG_WARN, "no su: the kernel module cannot be installed");
    SetMsg(msg, msg_size, "the kernel module cannot be installed: no su on this player");
    return result = DVFP_MODULE_NO_ROOT;
  }

  // su answers only while the firmware's root access is on: ask the user to
  // switch it on for the installation (an app may set the property on this
  // firmware), then restore the previous state
  std::string previous;
  bool switched = false;
  if (!SuWorks())
  {
    if (ReadLine(declined) == BundledVersion())
    {
      Log(ANDROID_LOG_INFO, "root access off, the module installation was declined earlier");
      SetMsg(msg, msg_size, "installation declined");
      return result = DVFP_MODULE_DECLINED;
    }
    const bool yes = ask && ask(opaque, "Dolby Vision FEL",
                                "To play Dolby Vision FEL with its enhancement layer, a kernel module is "
                                "installed once. This needs root access, which is switched off on this "
                                "player.\n\nSwitch root access on for the installation? It is switched off "
                                "again afterwards.") > 0;
    if (!yes)
    {
      std::ofstream(declined, std::ios::trunc) << BundledVersion() << '\n';
      Log(ANDROID_LOG_INFO, "root access off, the module installation declined");
      SetMsg(msg, msg_size, "not installed: FEL plays without the enhancement layer");
      return result = DVFP_MODULE_DECLINED;
    }
    Run(std::string("getprop ") + ROOT_PROP, nullptr, &previous);
    Run(std::string("setprop ") + ROOT_PROP + " 1", "root access");
    switched = true;
    bool ok = false;
    for (int i = 0; i < 20 && !ok; i++)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      ok = SuWorks();
    }
    Log(ANDROID_LOG_INFO, "root access switched on (was '%s'): %s", previous.c_str(),
        ok ? "su works" : "su still unavailable");
    if (!ok)
    {
      Run(std::string("setprop ") + ROOT_PROP + " '" + previous + "'", "root access");
      SetMsg(msg, msg_size, "root access could not be switched on");
      return result = DVFP_MODULE_NO_ROOT;
    }
  }

  const int rc = Run("timeout 90 su -c 'sh " + script + " " + ko + "'", "module install");
  unlink(ko.c_str());
  const bool ready = Ready();
  // the video processor beside it (the user's yes just now covers it), before root access goes back off: that is
  // init's "stop sud" some time after the property, which kills what runs as root by then - su still answered here,
  // and dvfel_vp's installation was cut off
  if (ready)
    VpStep(d, ask, opaque, true, true);
  if (switched)
  {
    Run(std::string("setprop ") + ROOT_PROP + " '" + previous + "'", "root access");
    Log(ANDROID_LOG_INFO, "root access restored to '%s'", previous.c_str());
  }
  if (!ready)
  {
    Log(ANDROID_LOG_WARN, "kernel module installation failed (status %d)", rc);
    SetMsg(msg, msg_size, "kernel module not installed (see the log, tag dvfelplay)");
    return result = DVFP_MODULE_FAILED;
  }
  unlink(declined.c_str());
  Log(ANDROID_LOG_INFO, "kernel module %s installed", version);
  SetMsg(msg, msg_size, "kernel module installed");
  return result = DVFP_MODULE_INSTALLED;
}

const char* dvfp_bundled_module_version(void)
{
  size_t size;
  return BundledKo(size) ? BundledVersion() : "";
}

} // extern "C"
