#include "arm64_loader_io.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
static std::vector<uint8_t> load(const char *path) {
  std::ifstream f(path, std::ios::binary);
  if (!f)
    throw std::runtime_error(path);
  return {std::istreambuf_iterator<char>(f), {}};
}
int main(int argc, char **argv) {
  try {
    if (argc != 8)
      throw std::runtime_error(
          "so stream reference package cache chunk accept|reject");
    auto ref = load(argv[3]);
    auto input = load(argv[2]);
    auto r = tvbox::runArm64LoaderIO(load(argv[1]), input,
                                     {argv[4], argv[5], std::stoul(argv[6])});
    std::cout << "registered=" << r.registered_methods
              << " read=" << r.bytes_read << " calls=" << r.reads
              << " closed=" << r.stream_closed << " dest=" << r.guest_path
              << " size=" << r.archive.size() << " lookup=" << r.requested_class
              << '\n';
    if (r.bytes_read != input.size() || !r.stream_closed)
      return 2;
    if (std::string(argv[7]) == "reject")
      return r.reached_dex_lookup || !r.archive.empty();
    return !(r.reached_dex_lookup && !r.archive.empty() && r.archive == ref);
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
