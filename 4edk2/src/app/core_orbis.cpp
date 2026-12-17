// 42EDK II - console-only actions (free space, BinLoader, HTTP).

#include "core.h"
#include "update.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/Http.h>
#include "manager.h"
#include <orbis/Ssl.h>
#include <orbis/Net.h>

namespace core {

const char *kPayload = "/app0/assets/ps4-uefi.bin";      // bundled; an installed copy wins (PayloadPath)

// FreeBSD 9 struct statfs (the Orbis kernel's layout), padded generously
struct BsdStatfs {
  uint32_t f_version, f_type;
  uint64_t f_flags, f_bsize, f_iosize, f_blocks, f_bfree;
  int64_t  f_bavail;
  uint8_t  rest[1024];
};

}  // namespace core

// The toolchain's libc is musl: its statfs() does not match the Orbis kernel,
// and the kernel refuses statfs("/data") from the application sandbox
// (EPERM).  Two ways that do not go through a path:
//   1. libkernel's _fstatfs() on an open descriptor inside /data/4edk2
//   2. ShellCore's own figure for the user partition (/data lives on it)
extern "C" int _fstatfs (int, core::BsdStatfs *);
// GoldHEN SDK (MIT, github.com/GoldHEN/GoldHEN_Plugins_SDK): its kernel commands go
// through syscall 500; JAILBREAK lifts the sandbox, UNJAILBREAK puts the saved creds back.
struct GhJailbreakBackup {
  uint32_t cr_uid, cr_ruid, cr_rgid, cr_groups;
  uint64_t cr_paid;
  uint64_t cr_caps[2];
  void *cr_prison, *fd_cdir, *fd_jdir, *fd_rdir;
};
enum { GH_SDK_CMD_JAILBREAK = 2, GH_SDK_CMD_UNJAILBREAK = 3 };
// a raw syscall instruction: libc's syscall() answers ENOSYS for numbers it does not know
static int GhCmd (uint64_t cmd, void *data)
{
  long ret;
  bool cf;
  __asm__ volatile ("syscall" : "=a"(ret), "=@ccc"(cf) : "a"(500L), "D"(cmd), "S"(data) : "rcx", "r11", "memory");
  return cf ? -(int)ret : (int)ret;
}

struct AcInitParam  { char reserved[32]; };
struct AcBootParam  { char reserved1[4]; uint32_t attr; char reserved2[32]; };
struct AcMountPoint { char data[16]; };
extern "C" int sceAppContentInitialize (const AcInitParam *, AcBootParam *) __asm__("sceAppContentInitialize");
extern "C" int AcTempMount2 (int, AcMountPoint *) __asm__("sceAppContentTemporaryDataMount2");
extern "C" int AcTempAvailKb (const AcMountPoint *, size_t *) __asm__("sceAppContentTemporaryDataGetAvailableSpaceKb");
static inline int AcInitialize (const AcInitParam *i, AcBootParam *b) { return sceAppContentInitialize(i, b); }
typedef int (*UserPartFn)(uint64_t *, uint64_t *);

namespace core {

static long long FreeBytesSandboxed (void);

// The HDD's free space is only visible outside the app's sandbox: step out through
// GoldHEN for the one statfs, then step back in.
static long long FreeBytesNow (void)
{
  static bool said;
  GhJailbreakBackup jb;
  memset(&jb, 0, sizeof(jb));
  int j = GhCmd(GH_SDK_CMD_JAILBREAK, &jb);
  long long got = -1;
  if (j == 0) {
    BsdStatfs sf;
    static const char *mounts[] = { "/user", "/data" };
    for (int i = 0; (got < 0) && (i < 2); i++) {
      memset(&sf, 0, sizeof(sf));
      int fd = open(mounts[i], O_RDONLY);
      int r = (fd >= 0) ? _fstatfs(fd, &sf) : -1;
      int e = errno;
      if (fd >= 0) close(fd);
      if (!said) FileLog("free space: jailbroken fstatfs %s fd %d ret %d errno %d bsize %llu blocks %llu bavail %lld",
                         mounts[i], fd, r, e, (unsigned long long)sf.f_bsize, (unsigned long long)sf.f_blocks, (long long)sf.f_bavail);
      if ((r == 0) && (sf.f_bsize >= 512) && (sf.f_blocks > 0))
        got = (sf.f_bavail > 0) ? (long long)((uint64_t)sf.f_bavail * sf.f_bsize) : 0;
    }
    int u = GhCmd(GH_SDK_CMD_UNJAILBREAK, &jb);
    if (!said) FileLog("free space: GoldHEN jailbreak %d, unjailbreak %d", j, u);
  } else if (!said) {
    FileLog("free space: GoldHEN jailbreak failed %d errno %d (GoldHEN running?)", j, errno);
  }
  said = true;
  return (got >= 0) ? got : FreeBytesSandboxed();
}

static long long FreeBytesSandboxed (void)
{
  static UserPartFn userPart;
  static bool       tried, said;
  BsdStatfs         sf;
  int               r1 = -1, e1 = 0, r2 = -1;
  long long         got = -1;

  memset(&sf, 0, sizeof(sf));
  mkdir(kAppDir, 0777);
  int fd = open(kAppDir, O_RDONLY);
  if (fd >= 0) {
    r1 = _fstatfs(fd, &sf);
    e1 = errno;
    close(fd);
    if ((r1 == 0) && (sf.f_bsize >= 512) && (sf.f_blocks > 0)) {
      got = (sf.f_bavail > 0) ? (long long)((uint64_t)sf.f_bavail * sf.f_bsize) : 0;
    }
  }

  // 2. libSceAppContent: the free space of the app's temporary data (/temp0), which lives
  //    on the user partition.  (The raw statfs syscall is gone on Orbis: ENOSYS.)
  if (got < 0) {
    static bool acTried;
    static int  acOk = -1;
    static AcMountPoint mp;
    if (!acTried) {
      acTried = true;
      int l = sceSysmoduleLoadModule(ORBIS_SYSMODULE_APP_CONTENT);
      AcInitParam  ip; memset(&ip, 0, sizeof(ip));
      AcBootParam  bp; memset(&bp, 0, sizeof(bp));
      int i = AcInitialize(&ip, &bp);
      memset(&mp, 0, sizeof(mp));
      int m = AcTempMount2(0, &mp);
      if (m != 0) m = AcTempMount2(1, &mp);          // first use: format it
      acOk = m;
      FileLog("free space: appcontent load %x init %x temp mount %x at %.16s", l, i, m, mp.data);
    }
    if (acOk == 0) {
      size_t kb = 0;
      int r = AcTempAvailKb(&mp, &kb);
      if (!said) FileLog("free space: temp data available %x -> %llu KiB", r, (unsigned long long)kb);
      // not used: on the console this is the app's temp quota (~0.9 GiB), not the HDD's free space
      (void)r;
    }
  }

  if (got < 0) {
    if (!tried) {
      tried = true;
      // By bare name the loader looks the system library up itself; the
      // sandboxed paths are further tries.  Every result goes to the log.
      const char *word = sceKernelGetFsSandboxRandomWord();
      char        cand[4][128];
      snprintf(cand[0], sizeof(cand[0]), "libSceShellCoreUtil.sprx");
      snprintf(cand[1], sizeof(cand[1]), "/%s/common/lib/libSceShellCoreUtil.sprx", (word != NULL) ? word : "system");
      snprintf(cand[2], sizeof(cand[2]), "/%s/priv/lib/libSceShellCoreUtil.sprx", (word != NULL) ? word : "system");
      snprintf(cand[3], sizeof(cand[3]), "/system/common/lib/libSceShellCoreUtil.sprx");
      for (int i = 0; (i < 4) && (userPart == NULL); i++) {
        int   h = (int)sceKernelLoadStartModule(cand[i], 0, NULL, 0, NULL, NULL);
        void *a = NULL;
        int   d = (h > 0) ? sceKernelDlsym(h, "sceShellCoreUtilGetFreeSizeOfUserPartition", &a) : -1;
        if ((d == 0) && (a != NULL)) userPart = (UserPartFn)a;
        FileLog("free space: load %s -> handle %x dlsym %x", cand[i], h, d);
      }
    }
    if (userPart != NULL) {
      uint64_t fr = 0, total = 0;
      r2 = userPart(&fr, &total);
      if ((r2 == 0) && (total > 0) && (fr <= total)) got = (long long)fr;
      if (!said) FileLog("free space: user partition call %x free %llu total %llu", r2, (unsigned long long)fr, (unsigned long long)total);
    }
  }

  if (!said) {
    said = true;
    FileLog("free space: _fstatfs ret %d errno %d bsize %llu blocks %llu bavail %lld -> %lld bytes",
            r1, e1, (unsigned long long)sf.f_bsize, (unsigned long long)sf.f_blocks, (long long)sf.f_bavail, got);
  }
  return got;
}

// The first measurement loads system modules and may format /temp0, which took long
// enough at start-up that the pad seemed dead: it runs on its own thread, every 2 s,
// and callers get the last value (-1 until the first one is in).
static volatile long long gFreeCached = -1;

static void *FreeWorker (void *)
{
  for (;;) {
    gFreeCached = FreeBytesNow();
    sceKernelUsleep(2000000);
  }
  return NULL;
}

long long FreeBytes (void)
{
  static bool started;
  if (!started) {
    started = true;
    OrbisPthread th;
    if (scePthreadCreate(&th, NULL, FreeWorker, NULL, "4edk2-free") != 0) gFreeCached = FreeBytesNow();
  }
  return gFreeCached;
}

bool BootUefi (void)
{
  const char *pl   = PayloadPath();
  long long   size = FileSize(pl);
  if (size <= 0) {
    LogMsg(true, "Payload missing: %s", pl);
    return false;
  }

  char *buf = (char *)malloc(size);
  int   fd  = open(pl, O_RDONLY);
  if ((buf == NULL) || (fd < 0) || (read(fd, buf, size) != size)) {
    LogMsg(true, "Cannot read payload");
    free(buf);
    if (fd >= 0) close(fd);
    return false;
  }
  close(fd);

  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family      = AF_INET;
  a.sin_port        = htons(9090);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if ((s < 0) || (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0)) {
    LogMsg(true, "BinLoader 127.0.0.1:9090 not reachable (enable GoldHEN BinLoader)");
    free(buf);
    if (s >= 0) close(s);
    return false;
  }
  long long off = 0;
  while (off < size) {
    ssize_t n = send(s, buf + off, size - off, 0);
    if (n <= 0) break;
    off += n;
  }
  close(s);
  free(buf);
  if (off == size) {
    LogMsg(false, "Payload sent (%lld bytes) - the console now boots UEFI", size);
    return true;
  }
  LogMsg(true, "Payload send failed at %lld/%lld", off, size);
  return false;
}

static int gNetInit;

static bool NetInit (void)
{
  if (gNetInit > 0) return true;
  if ((sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0) ||
      (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0) ||
      (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL) < 0)) {
    return false;
  }
  sceNetInit();
  int net = sceNetPoolCreate("4edk2net", 256 * 1024, 0);
  int ssl = sceSslInit(2 * 1024 * 1024U);
  int http = (net >= 0 && ssl >= 0) ? sceHttpInit(net, ssl, 1024 * 1024) : -1;
  if (http < 0) return false;
  gNetInit = http;
  return true;
}

// Only the small index is fetched without consent. Keep the platform's TLS
// verification enabled and pin both approved assets to the tag in that index.
using UpdateProgress = std::function<bool(long long, long long)>;
static bool Get(const std::string &url, std::string *index, const char *path,
                long long limit, const UpdateProgress &progress, bool &cancelled)
{
  int tpl = sceHttpCreateTemplate(gNetInit, "42EDK2/" APP_VERSION, ORBIS_HTTP_VERSION_1_1, 1);
  if (tpl < 0) return false;
  sceHttpSetConnectTimeOut(tpl, 10000000);
  sceHttpSetResolveTimeOut(tpl, 5000000);
  ((int (*)(int, unsigned))(void *)sceHttpSetRecvTimeOut)(tpl, 15000000);
  ((int (*)(int, int))(void *)sceHttpSetAutoRedirect)(tpl, 1);
  ((int (*)(int, size_t))(void *)sceHttpSetResponseHeaderMaxSize)(tpl, 65536);
  int conn = sceHttpCreateConnectionWithURL(tpl, url.c_str(), 1);
  int req = conn < 0 ? -1 : sceHttpCreateRequestWithURL(conn, ORBIS_METHOD_GET, url.c_str(), 0);
  int32_t status = 0;
  int err = req;
  bool ok = false;
  if (req >= 0 && (err = sceHttpSendRequest(req, nullptr, 0)) >= 0 &&
      (err = sceHttpGetStatusCode(req, &status)) >= 0 && status == 200) {
    int fd = index ? -1 : open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (index || fd >= 0) {
      char buf[16384];
      long long done = 0;
      for (;;) {
        if (progress && !progress(done, limit)) { cancelled = true; break; }
        int n = sceHttpReadData(req, buf, sizeof(buf));
        if (n <= 0) { ok = n == 0 && (index ? done > 0 : done == limit); break; }
        if (done + n > limit) break;
        if (index) index->append(buf, n);
        else if (write(fd, buf, n) != n) break;
        done += n;
      }
      if (fd >= 0) {
        if (fsync(fd) != 0) ok = false;
        if (close(fd) != 0) ok = false;
        if (!ok) unlink(path);
      }
    }
  }
  if (req >= 0) sceHttpDeleteRequest(req);
  if (conn >= 0) sceHttpDeleteConnection(conn);
  sceHttpDeleteTemplate(tpl);
  if (!ok && !cancelled) FileLog("Update GET failed: HTTP %d, err 0x%x", status, err);
  return ok;
}

#if REPEAT_UPDATE
// This build never consults or changes the normal Latest channel.
static const char *testUrl = "https://github.com/NarYuki/PS4-EDK2/releases/download/" TEST_TAG "/";
#endif
static const char *receipt = "/data/4edk2/firmware.version";
static int checkState; // 0 idle, 1 working, 2 ready, 3 error
static Release checked;

static void *CheckWorker(void *)
{
  std::string text;
  Release r;
  bool cancel = false;
#if REPEAT_UPDATE
  const char *base = testUrl;
#else
  const char *base = kUpdateUrl;
#endif
  bool ok = NetInit() && Get(std::string(base) + "42edk2-app-v1.bin", &text, nullptr, 576, {}, cancel)
            && ParseSignedIndex(text, r);
  if (ok) {
#if REPEAT_UPDATE
    r.offerFirmware = true;
#else
    const std::string path = std::string(kBootDir) + "/" + kFiles[0];
    int installed = 0;
    if (FileSize(path.c_str()) <= 0) {
      if (Matches(kPayload, r.firmware)) installed = VersionCode(r.version);
    } else if (!Matches(path.c_str(), r.firmware)) {
      FILE *f = fopen(receipt, "r");
      if (f) {
        char line[514];
        Release old;
        if (fgets(line, sizeof(line), f) && ParseRelease(line, old) && Matches(path.c_str(), old.firmware)) {
          installed = VersionCode(old.version);
          r.currentFirmware = old.tag;
        }
        fclose(f);
      }
    } else {
      installed = VersionCode(r.version);
    }
    r.offerFirmware = installed < VersionCode(r.version);
#endif
    checked = r;
  }
  __atomic_store_n(&checkState, ok ? 2 : 3, __ATOMIC_RELEASE);
  return nullptr;
}

bool StartCheck()
{
  if (__atomic_load_n(&checkState, __ATOMIC_ACQUIRE) != 0) return false;
  __atomic_store_n(&checkState, 1, __ATOMIC_RELEASE);
  OrbisPthread thread;
  if (scePthreadCreate(&thread, nullptr, CheckWorker, nullptr, "42EDK-update") == 0)
    scePthreadDetach(thread);
  else
    __atomic_store_n(&checkState, 3, __ATOMIC_RELEASE);
  return true;
}

bool PollCheck(Release &out, bool &ok)
{
  int state = __atomic_load_n(&checkState, __ATOMIC_ACQUIRE);
  if (state < 2) return false;
  ok = state == 2;
  if (ok) out = checked;
  __atomic_store_n(&checkState, 0, __ATOMIC_RELEASE);
  return true;
}

// Only the UI thread starts and consumes jobs. Workers never touch the UI
// or its log vector. State publication also publishes the final error text.
static Release job;
static bool installingApp;
static std::string failure;
static std::atomic<int> phase{0};
static std::atomic<bool> finished{false};
static UpdateResult outcome;
static bool running;
enum { Cancelled = -1, Verifying = 101, Installing = 102 };

static bool InstallFirmware(const std::string &path, const Release &r)
{
  std::string dst = std::string(kBootDir) + "/" + kFiles[0], bak = dst + ".bak";
  std::string phase = std::string(kBootDir) + "/" + kFiles[1], old = phase + ".bak";
  bool had = FileSize(dst.c_str()) >= 0, overridePresent = FileSize(phase.c_str()) >= 0;
  if (overridePresent && rename(phase.c_str(), old.c_str()) != 0) return false;
  // Rechecking the same build must not rotate a good recovery copy away.
  if (had && Matches(dst.c_str(), r.firmware)) {
    unlink(path.c_str());
    return true;
  }
  bool moved = had && rename(dst.c_str(), bak.c_str()) == 0;
  if ((had && !moved) || rename(path.c_str(), dst.c_str()) != 0) {
    if (moved) rename(bak.c_str(), dst.c_str());
    if (overridePresent) rename(old.c_str(), phase.c_str());
    return false;
  }
#if !REPEAT_UPDATE
  std::string tmp = std::string(receipt) + ".new";
  FILE *f = fopen(tmp.c_str(), "w");
  if (f) {
    int n = fprintf(f, "42EDK2-1 %s %s %lld %s %lld %s\n", r.tag.c_str(), r.version.c_str(),
                    r.firmware.size, r.firmware.hash.c_str(), r.manager.size, r.manager.hash.c_str());
    if (fclose(f) != 0 || n < 0 || rename(tmp.c_str(), receipt) != 0) unlink(tmp.c_str());
  }
#endif
  return true;
}

static void *DownloadWorker(void *)
{
  const Release &r = job;
  bool app = installingApp;
  const Asset &asset = app ? r.manager : r.firmware;
  const char *name = app ? "42edk2.self" : kFiles[0];
#if REPEAT_UPDATE
  std::string url = std::string(testUrl) + name;
#else
  std::string url = "https://github.com/NarYuki/PS4-EDK2/releases/download/" + r.tag + "/" + name;
#endif
  std::string path = app ? "/data/4edk2/manager.part" : std::string(kBootDir) + "/ps4-uefi.bin.new";
  bool cancelled = false;
  unlink(path.c_str());
  auto progress = [](long long n, long long size) {
    int old = phase.load();
    return old >= 0 && phase.compare_exchange_strong(old, (int)(n * 100 / size));
  };
  bool ok = Get(url, nullptr, path.c_str(), asset.size, progress, cancelled);
  if (!ok) failure = "Download failed";
  if (ok) {
    int old = phase.load();
    cancelled = old == Cancelled || !phase.compare_exchange_strong(old, Verifying);
  }
  if (ok && !cancelled && !Matches(path.c_str(), asset)) {
    failure = "SHA-256 or length mismatch";
    ok = false;
  }
  int expected = Verifying;
  if (ok && !cancelled && !phase.compare_exchange_strong(expected, Installing)) cancelled = true;
  if (cancelled || phase.load() == Cancelled) outcome = UpdateResult::Cancelled;
  else if (!ok) outcome = UpdateResult::Failed;
  else if (!app) {
    ok = InstallFirmware(path, r);
    if (!ok && failure.empty()) failure = "Firmware file replacement failed";
    outcome = ok ? UpdateResult::Installed : UpdateResult::Failed;
  } else {
    if (StageManager(path.c_str(), r)) outcome = UpdateResult::Staged;
    else {
      failure = "Could not stage verified 42EDK II update";
      outcome = UpdateResult::Failed;
    }
  }
  unlink(path.c_str());
  finished.store(true);
  return nullptr;
}

bool StartUpdate(const Release &release, bool app)
{
  if (running || __atomic_load_n(&checkState, __ATOMIC_ACQUIRE) != 0 ||
      (app && VersionCode(release.version) <= VersionCode(APP_VERSION))) return false;
  job = release;
  installingApp = app;
  failure.clear();
  phase.store(0);
  finished.store(false);
  OrbisPthread thread;
  int rc = scePthreadCreate(&thread, nullptr, DownloadWorker, nullptr, "42EDK-download");
  if (rc != 0) { LogMsg(true, "Download thread: 0x%x", rc); return false; }
  scePthreadDetach(thread);
  running = true;
  return true;
}

int UpdatePercent() { return phase.load(); }

bool CancelUpdate()
{
  int old = phase.load();
  while (running && !finished.load() && old >= 0 && old < Installing) {
    if (phase.compare_exchange_strong(old, Cancelled)) return true;
  }
  return false;
}

bool PollUpdate(UpdateResult &result, std::string &error)
{
  if (!running || !finished.load()) return false;
  running = false;
  result = outcome;
  error = failure;
  return true;
}

}  // namespace core
