#include <iostream>
#include "core.hpp"
using namespace unbox;
int main(int argc, char** argv) {
  if (argc < 4) { std::cerr << "usage: core_test extract|download <src> <outroot>\n"; return 2; }
  std::string mode = argv[1];
  std::atomic<bool> cancel{false};
  uint64_t lastd = 0, lastt = 0;
  auto prog = [&](uint64_t d, uint64_t t) { lastd = d; lastt = t; };
  try {
    fs::path out = from_utf8(argv[3]);
    fs::create_directories(out);
    if (mode == "download") {
      auto d = download(argv[2], out, prog, cancel);
      std::cout << "OK name=" << d.name << " bytes=" << lastd << " total=" << lastt << "\n";
    } else {
      auto r = extract(from_utf8(argv[2]), out, prog, cancel);
      std::cout << "OK archive=" << r.archive << " files=" << r.files << " dir=" << to_utf8(r.dir)
                << " progress=" << lastd << "/" << lastt << "\n";
    }
  } catch (const Error& e) { std::cout << "ERR " << e.what() << "\n"; return 1; }
  return 0;
}
