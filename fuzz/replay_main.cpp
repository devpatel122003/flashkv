// Runs a fuzz target over every file in the given directories, so the corpus
// doubles as a regression test in ordinary (non-clang, non-fuzzer) builds.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int main(int argc, char **argv) {
  size_t n = 0;
  for (int i = 1; i < argc; i++)
    for (auto &e : std::filesystem::directory_iterator(argv[i])) {
      std::ifstream f(e.path(), std::ios::binary);
      std::string s((std::istreambuf_iterator<char>(f)), {});
      LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t *>(s.data()),
                             s.size());
      ++n;
    }
  printf("replayed %zu inputs\n", n);
  return n ? 0 : 1;
}
