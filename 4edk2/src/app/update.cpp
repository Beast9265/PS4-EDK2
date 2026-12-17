#include "update.h"
#include <stdio.h>
#include <string.h>
extern "C" {
#include "../vendor/sha256.h"
}

namespace core {
int VersionCode(const std::string &s)
{
  if ((s.size() != 4 && s.size() != 5) || s[0] == '0' || s[s.size()-3] != '.') return -1;
  int n = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i == s.size()-3) continue;
    if (s[i] < '0' || s[i] > '9') return -1;
    n = 10*n + s[i]-'0';
  }
  return n;
}

static bool ParseAsset(const std::string &size, const std::string &hash, Asset &a)
{
  if (size.empty() || size.size() > 9 || hash.size() != 64 ||
      hash.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
  long long n = 0;
  for (char c : size) {
    if (c < '0' || c > '9') return false;
    n = n*10 + c-'0';
  }
  if (!n || n > 128*1024*1024) return false;
  a.size = n;
  a.hash = hash;
  return true;
}

bool ParseRelease(const std::string &text, Release &out)
{
  if (text.empty() || text.size() > 512 || text.back() != '\n') return false;
  std::string fields[7];
  size_t pos = 0;
  for (int i = 0; i < 7; ++i) {
    size_t end = text.find(i == 6 ? '\n' : ' ', pos);
    if (end == std::string::npos) return false;
    fields[i] = text.substr(pos, end-pos);
    pos = end+1;
  }
  Release r;
  r.tag = fields[1];
  r.version = fields[2];
  if (fields[0] == "42EDK2-2") {
    if (pos >= text.size() - 1 || text.size() - pos > 129) return false;
    r.name = text.substr(pos, text.size() - pos - 1);
    for (unsigned char c : r.name) if (c < 32 || c == 127) return false;
  } else {
    if (fields[0] != "42EDK2-1" || pos != text.size()) return false;
    r.name = r.tag;
  }
  if (VersionCode(r.version) < 0 ||
      r.tag.size() < 2 || r.tag.size() > 63 || r.tag[0] != 'v' || r.tag[1] < '0' || r.tag[1] > '9' ||
      r.tag.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.+-") != std::string::npos ||
      !ParseAsset(fields[3], fields[4], r.firmware) || !ParseAsset(fields[5], fields[6], r.package)) return false;
  out = r;
  return true;
}

const char kManagerId[] = "IV0000-UEFI00004_00-4EDK2MANAGER0000";

bool IsManagerPackage(const char *path)
{
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char header[0x70];
  bool ok = fread(header, 1, sizeof(header), f) == sizeof(header) &&
            !memcmp(header, "\177CNT", 4) && !memcmp(header + 0x40, kManagerId, sizeof(kManagerId));
  fclose(f);
  return ok;
}

bool Matches(const char *path, const Asset &expected)
{
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  SHA256_CTX ctx;
  sha256_init(&ctx);
  unsigned char buf[8192], digest[32];
  long long read = 0;
  while (read <= expected.size) {
    size_t n = fread(buf, 1, sizeof(buf), f);
    if (!n) break;
    sha256_update(&ctx, buf, n);
    read += n;
  }
  bool ok = read == expected.size && !ferror(f) && feof(f);
  fclose(f);
  if (!ok) return false;
  sha256_final(&ctx, digest);
  char hex[65];
  for (int i = 0; i < 32; ++i) snprintf(hex + i*2, 3, "%02x", digest[i]);
  return expected.hash == hex;
}
}
