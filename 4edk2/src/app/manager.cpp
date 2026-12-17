#include "manager.h"
#include "core.h"
#include "../vendor/ed25519/ed25519.h"
#include "release_key.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdio.h>
#include <orbis/SystemService.h>

namespace core {
#ifndef LOADER_VERSION
#define LOADER_VERSION APP_VERSION
#endif
#if REPEAT_UPDATE
static const char channel[] = TEST_TAG;
#else
static const char channel[] = "stable";
#endif

bool ParseSignedIndex(const std::string &data, Release &r)
{
  if (data.size() <= 64 || data.size() > 576) return false;
  auto p = reinterpret_cast<const unsigned char *>(data.data());
  if (!ed25519_verify(p, p+64, data.size()-64, kReleaseKey)) return false;
  const std::string prefix = std::string("42EDK2-APP-1/") + channel + " ";
  if (data.compare(64, prefix.size(), prefix) != 0) return false;
  Release parsed;
  if (!ParseRelease("42EDK2-2 " + data.substr(64+prefix.size()), parsed) ||
      parsed.package.size > 16777216) return false;
  parsed.manager = parsed.package;
  parsed.package = {};
  parsed.index = data;
  r = parsed;
  return true;
}

static std::string File(const char *suffix)
{
  return std::string(kAppDir) + "/manager-" + channel + suffix;
}

static bool Write(const std::string &path, const std::string &data)
{
  unlink(path.c_str());
  int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
  if (fd < 0) return false;
  bool ok = write(fd, data.data(), data.size()) == (ssize_t)data.size() && !fsync(fd);
  return close(fd) == 0 && ok;
}

static bool Read(const std::string &path, Release &r)
{
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  char buf[577];
  size_t n = fread(buf, 1, sizeof(buf), f);
  bool ok = feof(f) && !ferror(f);
  fclose(f);
  return ok && ParseSignedIndex(std::string(buf,n), r);
}

static std::string Image(const Release &r)
{
  return File("-") + r.manager.hash + ".self";
}

// Publish the signed index last. A partial download never becomes bootable.
bool StageManager(const char *download, const Release &release)
{
  Release next;
  if (!ParseSignedIndex(release.index, next) ||
      VersionCode(next.version) <= VersionCode(LOADER_VERSION) ||
      !Matches(download, next.manager)) return false;
  const auto image = Image(next);
  if (chmod(download, 0700) || rename(download, image.c_str())) return false;
  if (!Write(File(".new"), next.index)) return false;
  unlink(File(".starting").c_str());
  return rename(File(".new").c_str(), File(".pending").c_str()) == 0;
}

void LaunchManager()
{
  const auto pending = File(".pending"), starting = File(".starting");
  Release r;
  if (Read(pending, r)) {
    if (access(starting.c_str(), F_OK) && VersionCode(r.version) > VersionCode(LOADER_VERSION) &&
        Matches(Image(r).c_str(), r.manager) && Write(starting, r.index)) {
      int rc = sceSystemServiceLoadExec(Image(r).c_str(), nullptr);
      FileLog("42EDK II pending %s LoadExec returned 0x%x", r.version.c_str(), rc);
    }
    // A failed handoff or a crash before the first frame restores the last good app.
    unlink(pending.c_str());
    unlink(starting.c_str());
  }
  if (Read(File(".active"), r) && VersionCode(r.version) > VersionCode(LOADER_VERSION) &&
      Matches(Image(r).c_str(), r.manager)) {
    int rc = sceSystemServiceLoadExec(Image(r).c_str(), nullptr);
    FileLog("42EDK II active %s LoadExec returned 0x%x", r.version.c_str(), rc);
  }
}

void ConfirmManager()
{
  Release next, old;
  if (!Read(File(".starting"), next)) return;
#if !REPEAT_UPDATE
  if (next.version != APP_VERSION) return;
#endif
  bool previous = Read(File(".active"), old);
  if (rename(File(".starting").c_str(), File(".active").c_str())) return;
  unlink(File(".pending").c_str());
  if (previous && old.manager.hash != next.manager.hash) unlink(Image(old).c_str());
}
}
