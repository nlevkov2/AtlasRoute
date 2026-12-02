// Independently compiled simulator-side foundation consumer. Shares only declarative
// definitions; it does not link an engine matcher, valuation routine or candidate search.
#include <atlas/core/config.hpp>
#include <iostream>
// Confirm all declared profiles can be loaded before a future simulator is implemented.
int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  auto bundle = atlas::load_foundation_bundle(argv[1]);
  if (!bundle) {
    std::cerr << bundle.error().code << ":" << bundle.error().path;
    return 1;
  }
  for (const auto &p : bundle.value()->catalog->definitions().profiles)
    if (p.matcher.state != atlas::SupportState::declared)
      return 1;
  std::cout << "CONTRACT_ONLY simulator " << atlas::hash_hex(bundle.value()->root) << '\n';
  return 0;
}
