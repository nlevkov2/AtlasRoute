// Independently compiled engine-side foundation consumer. Uses typed exact economics
// and a complete immutable fixture without any marketlab books or operational headers.
#include <atlas/core/config.hpp>
#include <iostream>
// Resolve the reviewed catalog and demonstrate exact multiplier/quote arithmetic only.
int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  auto bundle = atlas::load_foundation_bundle(argv[1]);
  if (!bundle) {
    std::cerr << bundle.error().code << ":" << bundle.error().path;
    return 1;
  }
  const auto &first = bundle.value()->catalog->definitions().instruments.front();
  auto value = atlas::multiply(atlas::Rational::make(-37).value(), first.multiplier);
  if (!value || first.segment != atlas::SegmentId(1))
    return 1;
  std::cout << "CONTRACT_ONLY engine " << atlas::hash_hex(bundle.value()->root)
            << " exact=" << value.value().numerator() << "/" << value.value().denominator() << '\n';
  return 0;
}
