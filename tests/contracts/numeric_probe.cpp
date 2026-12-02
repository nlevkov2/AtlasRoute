// Line-oriented arithmetic driver for the independent Python Fraction/Decimal oracle.
// The driver calls public production primitives, never computes expected answers.
// Pipe-delimited text preserves malformed decimal whitespace and precision verbatim.
#include <atlas/core/numeric.hpp>
#include <atlas/core/ticks.hpp>
#include <iostream>
#include <string>
#include <vector>
namespace {
// Emit either the exact reduced value or its explicit stable numeric failure.
void emit(atlas::Result<atlas::Rational> value) {
  if (!value)
    std::cout << "ERR:" << atlas::numeric_error_name(value.error());
  else
    std::cout << value.value().numerator() << "/" << value.value().denominator();
}
// Emit an exact signed coefficient without any implicit scale interpretation.
void emit(atlas::Result<std::int64_t> value) {
  if (!value)
    std::cout << "ERR:" << atlas::numeric_error_name(value.error());
  else
    std::cout << value.value();
}
} // namespace
// Process one operation per input line, allowing large deterministic oracle batches.
int main() {
  std::string line;
  while (std::getline(std::cin, line)) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (std::size_t pos = 0; pos <= line.size(); ++pos)
      if (pos == line.size() || line[pos] == '|') {
        fields.push_back(line.substr(start, pos - start));
        start = pos + 1;
      }
    try {
      const auto &op = fields.at(0);
      if (op == "parse")
        emit(atlas::parse_decimal(fields.at(2), static_cast<unsigned>(std::stoul(fields.at(1))),
                                  fields.size() > 3 && fields[3] == "unsigned"));
      else if (op == "format") {
        auto formatted = atlas::format_decimal(std::stoll(fields.at(2)),
                                               static_cast<unsigned>(std::stoul(fields.at(1))));
        if (formatted)
          std::cout << formatted.value();
        else
          std::cout << "ERR:" << atlas::numeric_error_name(formatted.error());
      } else if (op == "rescale")
        emit(atlas::rescale_exact(std::stoll(fields.at(1)),
                                  static_cast<unsigned>(std::stoul(fields.at(2))),
                                  static_cast<unsigned>(std::stoul(fields.at(3)))));
      else {
        auto a = atlas::Rational::make(std::stoll(fields.at(1)), std::stoll(fields.at(2)));
        if (!a)
          emit(a);
        else if (op == "rat")
          emit(a);
        else if (op == "tick-up" || op == "tick-down") {
          const auto r = [](std::int64_t n, std::int64_t d = 1) {
            return atlas::Rational::make(n, d).value();
          };
          const std::vector<atlas::TickBand> bands = {{r(-100), r(0), r(0), r(1, 4)},
                                                      {r(0), r(1), r(1, 10), r(3, 10)},
                                                      {r(1), r(100), r(0), r(1, 2)}};
          emit(atlas::snap_tick(a.value(), bands,
                                op == "tick-up" ? atlas::Rounding::ceil : atlas::Rounding::floor));
        } else if (op == "floor")
          emit(atlas::round_integer(a.value(), atlas::Rounding::floor));
        else if (op == "ceil")
          emit(atlas::round_integer(a.value(), atlas::Rounding::ceil));
        else if (op == "even")
          emit(atlas::round_integer(a.value(), atlas::Rounding::nearest_ties_even));
        else {
          auto b = atlas::Rational::make(std::stoll(fields.at(3)), std::stoll(fields.at(4)));
          if (!b)
            emit(b);
          else if (op == "add")
            emit(atlas::add(a.value(), b.value()));
          else if (op == "sub")
            emit(atlas::subtract(a.value(), b.value()));
          else if (op == "mul")
            emit(atlas::multiply(a.value(), b.value()));
          else if (op == "div")
            emit(atlas::divide(a.value(), b.value()));
          else if (op == "cmp")
            std::cout << (a.value() < b.value() ? -1 : a.value() > b.value() ? 1 : 0);
          else
            std::cout << "ERR:INPUT";
        }
      }
    } catch (const std::exception &) {
      std::cout << "ERR:INPUT";
    }
    std::cout << '\n';
  }
}
