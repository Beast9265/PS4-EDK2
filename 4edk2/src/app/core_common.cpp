// 42EDK II - actions that only need POSIX (shared by the console build and
// the host preview).  Moved from the old main.cpp; behaviour unchanged.
#include "core.h"
#include "update.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#ifndef CORE_ROOT
#define CORE_ROOT ""            // the host preview points this at a sandbox
#endif

namespace core {

const char *kBootDir  = CORE_ROOT "/data/ps4-uefi";          // where the ps4-uefi payload looks
const char *kAppDir   = CORE_ROOT "/data/4edk2";
const char *kImgDir   = CORE_ROOT "/data/4edk2/img";
const char *kLogFile  = CORE_ROOT "/data/4edk2/log.txt";
const char *kVramFile = CORE_ROOT "/data/linux/boot/vram.txt";   // shown in the UI
const char *kFiles[NFILES] = { "ps4-uefi.bin", "phase4.bin" };
const char *kUpdateUrl = "https://github.com/NarYuki/PS4-EDK2/releases/latest/download/";

const char *PayloadPath ()
{
  static char p[256];
  snprintf(p, sizeof(p), "%s/%s", kBootDir, kFiles[0]);
  return FileSize(p) > 0 ? p : kPayload;
}
// The embedded UEFI image stores the UTF-16 build tag just before its
// BIOS vendor. Match the pair, including across read boundaries.
static std::string ReadBuildTag(FILE *f)
{
  const char16_t vendor[] = u"42UEFI";
  unsigned char buf[16384 + 192];
  size_t keep = 0;
  for (int block = 0; block < 8192; ++block) {
    size_t n = fread(buf + keep, 1, 16384, f);
    if (!n) break;
    n += keep;
    for (size_t i = 0; i + sizeof(vendor) <= n; ++i) {
      if (buf[i] != '4' || memcmp(buf+i, vendor, sizeof(vendor))) continue;
      for (size_t gap = 2; gap <= 18 && gap < i; ++gap) {
        size_t end = i - gap, j = end;
        if (buf[end] || buf[end+1]) continue;
        while (j >= 2 && !buf[j-1] && end-j < 126) {
          unsigned char c = buf[j-2];
          if (!c || !strchr("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.+-", c)) break;
          j -= 2;
        }
        std::string tag;
        for (; j < end; j += 2) tag += (char)buf[j];
        if (tag.compare(0, 4, "dev-") == 0 ||
            (tag.size() > 2 && tag[0] == 'v' && tag[1] >= '0' && tag[1] <= '9')) return tag;
      }
    }
    keep = n < 192 ? n : 192;
    memmove(buf, buf+n-keep, keep);
  }
  return "N/A";
}

std::string FileVersion(const char *path, int index)
{
  struct Entry { std::string path, tag; struct stat info; };
  static Entry entries[NFILES];
  struct stat st;
  if (index < 0 || index >= NFILES || stat(path, &st)) return "N/A";
  Entry &e = entries[index];
  if (e.path != path || e.info.st_ino != st.st_ino || e.info.st_size != st.st_size ||
      e.info.st_mtime != st.st_mtime) {
    FILE *f = fopen(path, "rb");
    if (!f) return "N/A";
    e.tag = ReadBuildTag(f);
    fclose(f);
    e.path = path;
    e.info = st;
  }
  return e.tag;
}

const int   kSizes[7] = { 8, 16, 32, 64, 128, 256, 512 };
const int   kVram[4]  = { 256, 512, 1024, 2048 };   // 256 MiB is the floor

static std::vector<LogLine> gLog;

// Everything worth knowing afterwards also goes to /data/4edk2/log.txt
// (fetch it over FTP): the console has no other place to look at.
void FileLog (const char *fmt, ...)
{
  char    buf[256];
  va_list ap;

  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
  buf[n++] = '\n';
  mkdir(kAppDir, 0777);
  int fd = open(kLogFile, O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (fd >= 0) {
    write(fd, buf, n);
    close(fd);
  }
}

const std::vector<LogLine> &Log () { return gLog; }

void LogMsg (bool err, const char *fmt, ...)
{
  char    buf[240];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (gLog.size() >= 200) gLog.erase(gLog.begin());
  gLog.push_back({ err, buf });
  printf("[4EDK2] %s\n", buf);
  FileLog("%s", buf);
}

// The firmware TPM's state (Ps4HvDxe HvTpm.c, mapped by Ps4ImgDiskDxe): a
// fully allocated 128 KiB file next to the images.  Created empty once; an
// existing one is never touched - it holds the TPM's seeds.
static void EnsureTpmNv (void)
{
  char path[256], part[256];
  const long long bytes = 128 << 10;

  snprintf(path, sizeof(path), "%s/ps4tpm.nv", kImgDir);
  if (FileSize(path) >= 0) return;
  snprintf(part, sizeof(part), "%s.part", path);
  unlink(part);
  int fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return;
  static char zero[128 << 10];
  bool ok = (write(fd, zero, sizeof(zero)) == (ssize_t)sizeof(zero)) && (fsync(fd) == 0);
  close(fd);
  if (!ok || (FileSize(part) != bytes) || (rename(part, path) != 0)) {
    unlink(part);
    LogMsg(true, "Could not create %s", path);
    return;
  }
  LogMsg(false, "Created %s (firmware TPM state)", path);
}

// The firmware's settings (Ps4ConfigLib, mapped by Ps4ImgDiskDxe like ps4tpm.nv): a fully allocated 64 KiB
// file here on the user partition, where no OS install reaches it.  Created empty once, never touched after.
static void EnsureSetupNv (void)
{
  char path[256], part[256];
  const long long bytes = 64 << 10;

  snprintf(path, sizeof(path), "%s/ps4setup.nv", kImgDir);
  if (FileSize(path) >= 0) return;
  snprintf(part, sizeof(part), "%s.part", path);
  unlink(part);
  int fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return;
  static char zero[64 << 10];
  bool ok = (write(fd, zero, sizeof(zero)) == (ssize_t)sizeof(zero)) && (fsync(fd) == 0);
  close(fd);
  if (!ok || (FileSize(part) != bytes) || (rename(part, path) != 0)) {
    unlink(part);
    LogMsg(true, "Could not create %s", path);
    return;
  }
  LogMsg(false, "Created %s (firmware settings)", path);
}

void Mkdirs (void)
{
  char p[256];
  mkdir(kAppDir, 0777);
  mkdir(kImgDir, 0777);
  snprintf(p, sizeof(p), "%s/data/linux", CORE_ROOT);
  mkdir(p, 0777);
  mkdir(kBootDir, 0777);
  EnsureTpmNv();
  EnsureSetupNv();
}

// libc's struct stat does not match the Orbis kernel layout: size via lseek
long long FileSize (const char *p)
{
  int fd = open(p, O_RDONLY);
  if (fd < 0) return -1;
  long long s = (long long)lseek(fd, 0, SEEK_END);
  close(fd);
  return s;
}

static bool CopyFile (const char *src, const char *dst)
{
  char tmp[256];
  snprintf(tmp, sizeof(tmp), "%s.new", dst);
  int in = open(src, O_RDONLY);
  if (in < 0) return false;
  int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out < 0) {
    close(in);
    return false;
  }
  static char buf[1 << 20];
  ssize_t n;
  bool ok = true;
  while ((n = read(in, buf, sizeof(buf))) > 0) {
    if (write(out, buf, n) != n) {
      ok = false;
      break;
    }
  }
  ok = ok && (n == 0);
  close(in);
  fsync(out);
  close(out);
  if (!ok) {
    unlink(tmp);
    return false;
  }
  return true;
}

// An app update replaces /app0, including its bundled fallback. Retain the
// active image only when no separate firmware exists and the bundle changes.
bool PreserveFirmware(const Asset &next)
{
  std::string dst = std::string(kBootDir) + "/" + kFiles[0];
  if (FileSize(dst.c_str()) > 0 || Matches(kPayload, next)) return true;
  struct stat st;
  if (lstat(dst.c_str(), &st) == 0 || errno != ENOENT) return false;
  std::string tmp = dst + ".new";
  long long size = FileSize(kPayload);
  if (size <= 0 || !CopyFile(kPayload, dst.c_str())) return false;
  if (FileSize(tmp.c_str()) != size || rename(tmp.c_str(), dst.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

// Swap <dst>.new into place, keeping the previous file as <dst>.bak.
void Commit (const char *dst)
{
  char tmp[256], bak[256];
  snprintf(tmp, sizeof(tmp), "%s.new", dst);
  snprintf(bak, sizeof(bak), "%s.bak", dst);
  unlink(bak);
  rename(dst, bak);
  rename(tmp, dst);
}


void Init ()
{
  Mkdirs();
  LogMsg(false, "Ready. Firmware: %s   Images: %s", kBootDir, kImgDir);
}

bool UpdateFromUsb (void)
{
#ifdef CORE_HOST_USB
  const char *roots[] = { CORE_HOST_USB };
#else
  const char *roots[] = { "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3" };
#endif
  const unsigned nroots = sizeof(roots) / sizeof(roots[0]);
  char src[256], dst[256];

  for (unsigned r = 0; r < nroots; r++) {
    snprintf(src, sizeof(src), "%s/4edk2/%s", roots[r], kFiles[0]);
    if (FileSize(src) <= 0) continue;
    Mkdirs();
    int done = 0;
    for (unsigned i = 0; i < NFILES; i++) {
      snprintf(src, sizeof(src), "%s/4edk2/%s", roots[r], kFiles[i]);
      snprintf(dst, sizeof(dst), "%s/%s", kBootDir, kFiles[i]);
      if (FileSize(src) < 0) continue;
      if (!CopyFile(src, dst)) {
        LogMsg(true, "Copy failed: %s (%s)", src, strerror(errno));
        return false;
      }
      done++;
    }
    for (unsigned i = 0; i < NFILES; i++) {
      snprintf(src, sizeof(src), "%s/4edk2/%s", roots[r], kFiles[i]);
      snprintf(dst, sizeof(dst), "%s/%s", kBootDir, kFiles[i]);
      if (FileSize(src) >= 0) Commit(dst);
    }
    LogMsg(false, "Installed %d file(s) from %s/4edk2 (old ones kept as .bak)", done, roots[r]);
    return true;
  }
  LogMsg(true, "No USB with 4edk2/ps4-uefi.bin found (FAT32/exFAT stick, folder 4edk2)");
  return false;
}

static int NextImageNumber (void)
{
  char path[256];
  int  n;

  for (n = 0; n < 100; n++) {
    snprintf(path, sizeof(path), "%s/disk%d.img", kImgDir, n);
    if (FileSize(path) < 0) break;
  }
  return n;
}

// Before anything is written: is there room for a disk of the chosen size?
bool CreateCheck (int gib, CreatePlan &plan)
{
  long long fr = FreeBytes();
  int       n  = NextImageNumber();

  Mkdirs();
  plan.number    = n;
  plan.gib       = gib;
  plan.freeBytes = fr;
  plan.fits      = false;
  if (n >= 100) {
    LogMsg(true, "Too many disk images (100): delete one first");
    return false;
  }
  if (fr >= 0) {
    long long need = ((long long)gib + KEEP_FREE_GIB) << 30;
    if (fr < need) {
      long long most = (fr >> 30) - KEEP_FREE_GIB;
      if (most < 0) most = 0;
      LogMsg(true, "Not enough free space for a %d GiB disk: %lld GiB free, %d GiB are kept for the PS4",
             gib, fr >> 30, KEEP_FREE_GIB);
      LogMsg(true, "The largest disk that fits now is %lld GiB", most);
      return false;
    }
  }
  plan.fits = true;
  return true;
}

// The firmware reaches an image by mapping the file's blocks on the encrypted
// user partition (as PS4 Linux' "blockmap" does) and then reads and writes
// those blocks directly, without Orbis.  A sparse file has no blocks to map,
// so every byte is written here once - the same way the PS4 Linux installer
// creates its disks.  Written as <name>.part and renamed when complete:
// an interrupted job never leaves a half-allocated image behind.
bool CreateImage (int gib, const std::function<void (const Progress &)> &progress, const std::function<bool ()> &cancel)
{
  char path[256], part[256];
  int  n = NextImageNumber();

  Mkdirs();
  snprintf(path, sizeof(path), "%s/disk%d.img", kImgDir, n);
  snprintf(part, sizeof(part), "%s.part", path);
  long long bytes = (long long)gib << 30;
  long long fr = FreeBytes();                   // again: time passed since the question
  if ((fr >= 0) && (fr < bytes + ((long long)KEEP_FREE_GIB << 30))) {
    LogMsg(true, "Not enough free space for a %d GiB disk: %lld GiB free, %d GiB are kept for the PS4",
           gib, fr >> 30, KEEP_FREE_GIB);
    return false;
  }
#ifdef CORE_HOST_SCALE
  bytes >>= CORE_HOST_SCALE;                    // host preview: MiB instead of GiB
#endif
  unlink(part);
  int fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0666);
  if (fd < 0) {
    LogMsg(true, "Create %s failed (%s)", part, strerror(errno));
    return false;
  }

  static char zero[4 << 20];
  long long done = 0;
  bool ok = true, cancelled = false;
  time_t t0 = time(NULL);
  Progress pr = { n, gib, 0, bytes, 0, 0, false };
  LogMsg(false, "Creating %s (%d GiB): writing every block, Circle cancels", path, gib);
  progress(pr);
  while (done < bytes) {
    long long want = bytes - done;
    if (want > (long long)sizeof(zero)) want = sizeof(zero);
    ssize_t w = write(fd, zero, (size_t)want);
    if (w != (ssize_t)want) {
      LogMsg(true, "Write failed at %lld MiB (%s)", done >> 20, (w < 0) ? strerror(errno) : "disk full");
      ok = false;
      break;
    }
    done += w;
    if (((done >> 22) % 16) == 0 || done == bytes) {      // every 64 MiB
      long el = (long)(time(NULL) - t0);
      pr.done        = done;
      pr.mibPerSec   = (el > 0) ? (done >> 20) / el : 0;
      pr.minutesLeft = (pr.mibPerSec > 0) ? ((long)(((bytes - done) >> 20) / pr.mibPerSec) + 59) / 60 : 0;
      progress(pr);
      if (cancel()) { cancelled = true; break; }
    }
  }
  if (ok && !cancelled) {
    pr.flushing = true;
    progress(pr);
    ok = (fsync(fd) == 0);
  }
  close(fd);
  if (!ok || cancelled) {
    unlink(part);
    LogMsg(!cancelled, cancelled ? "Cancelled, %s removed" : "Failed, %s removed", part);
    return false;
  }
  if ((FileSize(part) != bytes) || (rename(part, path) != 0)) {
    LogMsg(true, "Could not finish %s (%s)", path, strerror(errno));
    unlink(part);
    return false;
  }
  LogMsg(false, "Created %s (%d GiB, fully allocated, %ld s)", path, gib, (long)(time(NULL) - t0));
  return true;
}

std::vector<Image> ScanImages ()
{
  std::vector<Image> v;
  DIR *d = opendir(kImgDir);
  if (d == NULL) return v;
  struct dirent *e;
  while (((e = readdir(d)) != NULL) && (v.size() < 32)) {
    size_t l = strlen(e->d_name);
    char   p[256];
    if ((l > 9) && (strcmp(e->d_name + l - 9, ".img.part") == 0)) {   // left by a job that was cut off
      snprintf(p, sizeof(p), "%s/%s", kImgDir, e->d_name);
      unlink(p);
      continue;
    }
    if ((l > 4) && (strcmp(e->d_name + l - 4, ".img") == 0)) {
      snprintf(p, sizeof(p), "%s/%s", kImgDir, e->d_name);
      v.push_back({ std::string(e->d_name).substr(0, 63), FileSize(p) });
    }
  }
  closedir(d);
  return v;
}

bool DeleteImage (const std::string &name)
{
  char p[256];
  snprintf(p, sizeof(p), "%s/%s", kImgDir, name.c_str());
  if (unlink(p) == 0) {
    LogMsg(false, "Deleted %s", p);
    return true;
  }
  LogMsg(true, "Delete %s failed (%s)", p, strerror(errno));
  return false;
}

// ---------------------------------------------------------------- VRAM carve-out
// Spec: docs/loader/README.md "Spec for the 42EDK II app".  vram.txt is
// plain decimal MiB; the AIO loader reads /data/linux/boot/vram.txt, the
// ps4-uefi payload /data/ps4-uefi/vram.txt - both are written.  No file =
// 2048, so the default is set by deleting the files, never by writing 2048.
// A vram.txt on a USB stick wins over both (the UI warns).

static const char *kVramFiles[2] = { CORE_ROOT "/data/linux/boot/vram.txt", CORE_ROOT "/data/ps4-uefi/vram.txt" };

static int ReadVramFile (const char *path, bool *present)
{
  char b[32] = { 0 };
  int  fd = open(path, O_RDONLY);
  *present = fd >= 0;
  if (fd < 0) return VRAM_DEFAULT;
  ssize_t n = read(fd, b, sizeof(b) - 1);
  close(fd);
  int v = (n > 0) ? atoi(b) : 0;
  return (v >= 32 && v <= 4096) ? v : VRAM_DEFAULT;   // the loader's own range check
}

int VramMiB ()
{
  bool p;
  for (const char *f : kVramFiles) {
    int v = ReadVramFile(f, &p);
    if (p) return v;
  }
  return VRAM_DEFAULT;
}

bool VramIsSet ()
{
  bool p, any = false;
  for (const char *f : kVramFiles) { ReadVramFile(f, &p); any |= p; }
  return any;
}

std::string VramUsbOverride ()
{
#ifdef CORE_HOST_USB
  const char *c[] = { CORE_HOST_USB "/vram.txt", CORE_HOST_USB "/ps4-uefi/vram.txt" };
#else
  const char *c[] = { "/mnt/usb0/vram.txt", "/mnt/usb1/vram.txt", "/mnt/usb0/ps4-uefi/vram.txt", "/mnt/usb1/ps4-uefi/vram.txt" };
#endif
  for (const char *p : c) if (FileSize(p) >= 0) return p;
  return "";
}

static bool WriteVram (const char *path, int mib)
{
  char tmp[256], s[16];
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  int  len = snprintf(s, sizeof(s), "%d\n", mib);
  int  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  bool ok = (fd >= 0) && (write(fd, s, len) == len);
  if (fd >= 0) {
    fsync(fd);
    close(fd);
  }
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    LogMsg(true, "Could not write %s (%s)", path, strerror(errno));
    return false;
  }
  return true;
}

bool SetVramMiB (int mib)
{
  bool okv = false;
  for (int v : kVram) okv |= (v == mib);
  if (!okv) {
    LogMsg(true, "VRAM %d MiB is not offered", mib);
    return false;
  }
  Mkdirs();
  char d[256];
  snprintf(d, sizeof(d), "%s/data/ps4-uefi", CORE_ROOT);
  mkdir(d, 0777);
  bool ok = true;
  if (mib == VRAM_DEFAULT) {
    for (const char *f : kVramFiles) {
      if ((unlink(f) != 0) && (errno != ENOENT)) {
        LogMsg(true, "Could not delete %s (%s)", f, strerror(errno));
        ok = false;
      }
    }
    if (ok) LogMsg(false, "VRAM carve-out back to the default %d MiB (vram.txt removed), used from the next boot", mib);
  } else {
    for (const char *f : kVramFiles) ok &= WriteVram(f, mib);
    if (ok) LogMsg(false, "VRAM carve-out set to %d MiB (%s, %s), used from the next boot", mib, kVramFiles[0], kVramFiles[1]);
  }
  std::string usb = VramUsbOverride();
  if (!usb.empty()) LogMsg(true, "%s is on a USB stick and wins over this setting", usb.c_str());
  return ok;
}

// ---------------------------------------------------------------- early display (phase4)
// Off by default. Store both values explicitly for older firmware and
// mirror the setting into an existing AIO bootargs.txt.
static const char *kEarlyConFile = CORE_ROOT "/data/ps4-uefi/earlycon.txt";

static std::string BootArgsPath () { return std::string(kBootDir) + "/bootargs.txt"; }

static bool ReadSmall (const char *path, std::string *out)
{
  char b[4096];
  int  fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  ssize_t n = read(fd, b, sizeof(b) - 1);
  close(fd);
  if (n < 0 || n == (ssize_t)sizeof(b) - 1) return false; // Never rewrite a truncated file.
  out->assign(b, (size_t)n);
  return true;
}

static bool WriteSmall (const char *path, const std::string &s)
{
  char tmp[300];
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  int  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  bool ok = (fd >= 0) && (write(fd, s.data(), s.size()) == (ssize_t)s.size());
  if (fd >= 0) {
    fsync(fd);
    close(fd);
  }
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    LogMsg(true, "Could not write %s (%s)", path, strerror(errno));
    return false;
  }
  return true;
}

bool EarlyDisplayOn ()
{
  std::string s;
  return ReadSmall(kEarlyConFile, &s) && !s.empty() && s[0] == '1' &&
         (s.size() == 1 || s[1] == '\n' || s[1] == '\r');
}

bool SetEarlyDisplay (bool on)
{
  Mkdirs();
  char d[256];
  snprintf(d, sizeof(d), "%s/data/ps4-uefi", CORE_ROOT);
  mkdir(d, 0777);
  bool ok = WriteSmall(kEarlyConFile, on ? "1\n" : "0\n");
  std::string args;
  std::string ba = BootArgsPath();
  if (ok && ReadSmall(ba.c_str(), &args)) {
    const char *token = on ? "ps4.earlycon=1" : "ps4.earlycon=0";
    std::string s = args;
    bool found = false;
    size_t i = 0;
    while ((i = s.find_first_not_of(" \t\r\n", i)) != std::string::npos) {
      size_t end = s.find_first_of(" \t\r\n", i);
      if (s.compare(i, 13, "ps4.earlycon=") == 0) {
        s.replace(i, end - i, token);
        found = true;
        i += 14;
      } else if (end == std::string::npos) {
        break;
      } else {
        i = end;
      }
    }
    if (!found) {
      size_t last = s.find_last_not_of(" \t\r\n");
      if (last == std::string::npos) s.insert(0, token);
      else s.insert(last + 1, std::string(" ") + token);
    }
    if (s != args) ok = WriteSmall(ba.c_str(), s);
  }
  if (ok) LogMsg(false, "Early boot screen %s, used from the next boot", on ? "on" : "off");
  return ok;
}

}  // namespace core
