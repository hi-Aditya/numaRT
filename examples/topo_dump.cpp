// topo_dump: print the topology numart sees. Used for environment capture.
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>

#include "numart/topology.hpp"

int main(int argc, char** argv) {
  bool json = false;
  numart::DiscoverOptions opt;
  bool custom = false;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--json")) json = true;
    else if (!std::strcmp(argv[i], "--sysfs") && i + 1 < argc) { opt.sysfs_root = argv[++i]; custom = true; }
    else if (!std::strcmp(argv[i], "--proc") && i + 1 < argc) { opt.proc_root = argv[++i]; custom = true; }
    else { std::fprintf(stderr, "usage: %s [--json] [--sysfs ROOT] [--proc ROOT]\n", argv[0]); return 2; }
  }
  try {
    const numart::Topology t = custom ? numart::discover(opt) : numart::Topology::system();
    std::cout << (json ? t.to_json() : t.to_text()) << "\n";
  } catch (const std::exception& e) {
    std::fprintf(stderr, "topology discovery failed: %s\n", e.what());
    return 1;
  }
  return 0;
}
