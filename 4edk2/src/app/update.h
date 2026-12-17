#pragma once
#include <functional>
#include <string>

namespace core {
struct Asset {
  long long size = 0;
  std::string hash;
};
struct Release {
  std::string tag, version, name;
  Asset firmware, package, manager;
  std::string index;
  bool offerFirmware = false;
  std::string currentFirmware;
};
int VersionCode(const std::string &s);
bool ParseRelease(const std::string &text, Release &out);
bool Matches(const char *path, const Asset &expected);
bool PreserveFirmware(const Asset &next);
bool StartCheck();
bool PollCheck(Release &out, bool &ok);
bool IsManagerPackage(const char *path);
extern const char kManagerId[];
enum class UpdateResult { Staged, Installed, Cancelled, Failed };
bool StartUpdate(const Release &release, bool app);
int UpdatePercent(); // 0..100 downloading, 101 verifying, 102 installing
bool CancelUpdate();
bool PollUpdate(UpdateResult &result, std::string &error);
}
