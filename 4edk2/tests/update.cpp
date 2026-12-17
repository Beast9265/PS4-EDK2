#include "../src/app/update.h"
#include <cassert>
#include <fstream>
#include <iterator>
using namespace core;

int main(int argc, char **argv)
{
  assert(argc == 4 || argc == 5);
  std::ifstream f(argv[1]);
  std::string text((std::istreambuf_iterator<char>(f)), {});
  Release r;
  assert(ParseRelease(text, r));
  assert(r.name == (argc == 5 ? argv[4] : r.tag));
  assert(VersionCode("1.21") > VersionCode("1.20"));
  assert(VersionCode("2.00") > VersionCode("1.99"));
  assert(VersionCode("1.9") < 0 && VersionCode("1.2x") < 0);
  assert(Matches(argv[2], r.firmware) && Matches(argv[3], r.package));
  assert(!Matches(argv[3], r.firmware));
  assert(IsManagerPackage(argv[3]));
  assert(!IsManagerPackage(argv[2]));
  Asset wrong = r.package;
  wrong.hash[0] = wrong.hash[0] == 'f' ? '0' : 'f';
  assert(!Matches(argv[3], wrong));
  wrong = r.package;
  --wrong.size;
  assert(!Matches(argv[3], wrong));
  assert(!ParseRelease(text + "x", r));
  assert(!ParseRelease(text.substr(0, text.size()-2), r));
  assert(!ParseRelease("42EDK2-1 v1/../x" + text.substr(text.find(' ', 9)), r));
  assert(!ParseRelease(std::string(513, 'x'), r));
}
