// Engine observability export. See export.hpp.
// Ownership: engine host workstream; core thread only.
#include <atlas/engine/export.hpp>

namespace atlas::engine {

Exporter::Exporter(const std::filesystem::path &path, std::size_t capacity, std::string host,
                   std::string boot)
    : writer_(path, capacity), host_(std::move(host)), boot_(std::move(boot)) {}

// Common header first (schema, seq, kind, clock, t_ns), then the event's own fields.
void Exporter::emit(std::string_view kind, std::int64_t t_ns, nlohmann::json body) {
  nlohmann::ordered_json line;
  line["schema"] = kEngineExportSchema;
  line["seq"] = ++seq_;
  line["kind"] = kind;
  line["clock"] = {
      {"id", 3}, {"epoch", 1}, {"domain", "LOCAL_MONOTONIC"}, {"host", host_}, {"boot", boot_}};
  line["t_ns"] = t_ns;
  for (auto it = body.begin(); it != body.end(); ++it)
    line[it.key()] = it.value();
  writer_.write(line.dump() + '\n');
}

std::string exact(const Rational &value) {
  if (value.denominator() == 1)
    return std::to_string(value.numerator());
  return std::to_string(value.numerator()) + '/' + std::to_string(value.denominator());
}

} // namespace atlas::engine
