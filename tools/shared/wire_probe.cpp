// Batch non-sending codec probe used by independent Python consumers. Each input
// line contains a protocol family and hexadecimal bytes. Output gives status,
// exact consumed length and re-encoded verified bytes, including concatenated input.
#include <atlas/wire/codec.hpp>
#include <iostream>
#include <sstream>
namespace w = atlas::wire;
// Render byte equality evidence without exposing any C++ layout assumptions.
std::string hex(const w::Bytes &bytes) {
  constexpr char chars[] = "0123456789abcdef";
  std::string out;
  for (auto b : bytes) {
    out += chars[b >> 4];
    out += chars[b & 15];
  }
  return out;
}
// Exercise a selected production decoder and encoder against owned batch input.
template <class Decode> void probe(const w::Bytes &bytes, Decode decode) {
  auto v = decode(bytes);
  std::cout << w::error_name(v.error) << ' ' << v.consumed;
  if (v) {
    auto encoded = w::encode(*v.frame);
    if (!encoded)
      std::cout << " ENCODE_" << w::error_name(encoded.error());
    else
      std::cout << ' ' << hex(encoded.value());
  }
  std::cout << '\n';
}
// Process independent test requests in one process to keep emulated CI bounded.
int main() {
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream input(line);
    std::string family, s;
    input >> family >> s;
    w::Bytes bytes;
    bool valid = s.size() % 2 == 0 && s.size() <= 262144;
    for (std::size_t i = 0; valid && i < s.size(); i += 2) {
      unsigned b{};
      auto part = s.substr(i, 2);
      std::istringstream in(part);
      in >> std::hex >> b;
      if (!in || b > 255)
        valid = false;
      else
        bytes.push_back(static_cast<std::uint8_t>(b));
    }
    if (!valid) {
      std::cout << "HEX 0\n";
      continue;
    }
    if (family == "gateway")
      probe(bytes, w::decode_gateway);
    else if (family == "market")
      probe(bytes, [](const auto &b) { return w::decode_market(b); });
    else if (family == "recovery")
      probe(bytes, w::decode_recovery);
    else if (family == "journal")
      probe(bytes, w::decode_journal_record);
    else if (family == "journal_header")
      probe(bytes, w::decode_journal_header);
    else if (family == "group")
      probe(bytes, w::decode_group);
    else
      std::cout << "TYPE 0\n";
  }
  return 0;
}
