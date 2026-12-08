// Independently compiled API/data foundation consumer. Demonstrates immutable topology,
// exact identity and normalized numeric JSON without exposing future HTTP commands.
#include <atlas/core/config.hpp>
#include <iostream>
// Read the same source bundle and emit its canonical typed, non-operational projection.
int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  auto bundle = atlas::load_foundation_bundle(argv[1]);
  if (!bundle) {
    std::cerr << bundle.error().code << ":" << bundle.error().path;
    return 1;
  }
  if (bundle.value()->configuration.segments.size() != 4)
    return 1;
  std::cout << atlas::describe_bundle(*bundle.value()) << '\n';
  return 0;
}
