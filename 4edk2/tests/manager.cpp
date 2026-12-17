#include "../src/app/manager.h"
#include <cassert>
#include <fstream>
#include <iterator>
using namespace core;
namespace core {
const char *kAppDir = ".";
void FileLog(const char *, ...) {}
}
static int launches;
static bool reject;
int sceSystemServiceLoadExec(const char *path, const char **)
{
  assert(std::ifstream(path).good());
  ++launches;
  if (reject) return -1;
  throw 42;
}
static void Launch()
{
  try { LaunchManager(); } catch (int rc) { assert(rc == 42); }
}
int main(int, char **argv)
{
  std::ifstream file(argv[1], std::ios::binary);
  std::string index((std::istreambuf_iterator<char>(file)), {});
  Release r;
  assert(ParseSignedIndex(index,r));
  assert(Matches(argv[2],r.manager));
  for (size_t i : {size_t(0),size_t(64),index.size()-1}) {
    auto bad = index;
    bad[i] ^= 1;
    assert(!ParseSignedIndex(bad,r));
  }
  assert(!ParseSignedIndex(index.substr(1),r));
  std::ofstream("temp") << "wrong";
  assert(!StageManager("temp", r));
  auto stage = [&] {
    std::ofstream("temp",std::ios::binary) << std::ifstream(argv[2],std::ios::binary).rdbuf();
    assert(StageManager("temp",r));
  };
  stage();
  reject = true;
  Launch(); Launch();
  assert(launches == 1);
  reject = false;
  stage();
  Launch(); Launch();  // no first frame, roll back
  assert(launches == 2);
  stage();
  Launch();
  assert(launches == 3);
  ConfirmManager();
  Launch();
  assert(launches == 4);
}
