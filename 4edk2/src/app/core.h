// 42EDK II - the manager's actions, free of any UI.
// core_orbis.cpp implements them on the console (unchanged behaviour of the
// old single-file main.cpp); host/core_host.cpp fakes them for the preview.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace core {

extern const char *kBootDir, *kAppDir, *kImgDir, *kPayload, *kLogFile, *kVramFile;
extern const char *kUpdateUrl;          // GitHub Releases, latest
enum { NFILES = 2 };
std::string FileVersion(const char *path, int index);
extern const char *kFiles[NFILES];      // [0] ps4-uefi.bin (required), [1] phase4.bin (optional override)
const char *PayloadPath ();             // installed ps4-uefi.bin, else the one bundled in the app
extern const int   kSizes[7];          // disk image sizes (GiB)
extern const int   kVram[4];           // carve-out choices (MiB)
enum { KEEP_FREE_GIB = 10, VRAM_DEFAULT = 256 };

struct LogLine {
  bool        err;
  std::string text;
};
const std::vector<LogLine> &Log ();     // most recent last (bounded)
void LogMsg (bool err, const char *fmt, ...);
void FileLog (const char *fmt, ...);    // log.txt only
void Mkdirs ();
void Commit (const char *dst);          // <dst>.new -> <dst>, old kept as .bak

void Init ();                           // directories, config, "Ready." line

long long FileSize (const char *path);  // -1: missing
long long FreeBytes ();                 // -1: unknown

bool BootUefi ();
bool UpdateFromUsb ();
struct CreatePlan {
  int       number;       // disk<N>.img
  int       gib;
  long long freeBytes;    // -1 unknown
  bool      fits;
};
bool CreateCheck (int gib, CreatePlan &plan);   // false: logged why not

struct Progress {
  int       number, gib;
  long long done, total;
  long long mibPerSec;
  long      minutesLeft;
  bool      flushing;
};
// progress() is called every 64 MiB; cancel() is polled there too.
bool CreateImage (int gib, const std::function<void (const Progress &)> &progress,
                  const std::function<bool ()> &cancel);

struct Image {
  std::string name;
  long long   size;
};
std::vector<Image> ScanImages ();
bool DeleteImage (const std::string &name);

int  VramMiB ();                        // value the loader will use
bool VramIsSet ();                      // a vram.txt exists
bool SetVramMiB (int mib);              // 2048 (default) deletes the files
std::string VramUsbOverride ();         // a USB vram.txt that wins, or ""
bool EarlyDisplayOn ();                 // phase4 shows the boot log on colour bars (default off)
bool SetEarlyDisplay (bool on);         // earlycon.txt + the ps4.earlycon= token of bootargs.txt

}  // namespace core
