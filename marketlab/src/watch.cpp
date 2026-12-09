// A terminal view of a scripted market, for demos. It plays the scenario in virtual time and
// redraws the public books from the published packets only (the same PublicView that serves the
// public feeds). Each scripted event is a story beat: its caption shows on top, and the view pauses
// there. Usage: atlas-marketlab-watch [--scenario FILE] [--bundle FILE] [--step] [--pace MS]
//                                     [--beat MS] [--tick MS] [--ms DURATION] [--filter A,B,...]
// --step waits for Enter at every beat. --pace is the real pause per frame (0: final screen only),
// --beat the pause at a beat without --step, --tick the simulated time between frames (0: a frame
// per market event). With a background market the defaults are pace 120, tick 100; without one,
// pace 800, tick 0. --filter shows only instruments whose name contains one of the comma-separated
// texts; without it every instrument that showed depth or traded is shown.
#include "marketlab/public_feeds.hpp"
#include "marketlab/virtual_run.hpp"

#include <nlohmann/json.hpp>

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>

using namespace marketlab;
using Json = nlohmann::json;

namespace {
bool color = false;
const char *paint(const char *code) { return color ? code : ""; }
constexpr const char *kGreen = "\x1b[32m", *kRed = "\x1b[31m", *kCyan = "\x1b[36m",
                     *kYellow = "\x1b[33m", *kBold = "\x1b[1m", *kDim = "\x1b[2m",
                     *kInverse = "\x1b[7m", *kReset = "\x1b[0m";

// One side of a book: explicit and implied quantity per price, best first, at most `rows`.
struct Row {
  std::string price, quantity, implied;
};
std::vector<Row> side(const Json &explicit_levels, const Json &implied_levels, bool bids,
                      std::size_t rows) {
  std::vector<Row> out;
  const auto find = [&](const std::string &price) -> Row & {
    for (auto &r : out)
      if (r.price == price)
        return r;
    return out.emplace_back(Row{price, "", ""});
  };
  for (const auto &l : explicit_levels)
    find(l["price"]).quantity = l["quantity"];
  for (const auto &l : implied_levels)
    find(l["price"]).implied = l["quantity"];
  // Display only: the decimal strings order correctly as doubles at these scales.
  std::sort(out.begin(), out.end(), [bids](const Row &a, const Row &b) {
    return bids ? std::stod(a.price) > std::stod(b.price) : std::stod(a.price) < std::stod(b.price);
  });
  if (out.size() > rows)
    out.resize(rows);
  return out;
}

// A one-line caption for each scripted event, read from the scenario file.
std::vector<std::pair<SimTime, std::string>> captions(const Json &file) {
  std::vector<std::pair<SimTime, std::string>> out;
  for (const auto &e : file["events"]) {
    std::string text = e["type"].get<std::string>();
    for (const char *key : {"side", "instrument", "quantity", "price", "state", "ref"})
      if (e.contains(key))
        text += std::string(!std::strcmp(key, "price") ? " @ " : " ") + e[key].get<std::string>();
    out.emplace_back(std::stoll(e["time_ns"].get<std::string>()), text);
  }
  return out;
}

bool wanted(const std::string &name, const std::vector<std::string> &filter,
            const std::set<std::string> &shown) {
  if (filter.empty())
    return shown.count(name) != 0;
  return std::any_of(filter.begin(), filter.end(),
                     [&](const auto &f) { return name.find(f) != std::string::npos; });
}

struct Screen {
  std::string title;
  std::vector<std::string> filter;
  std::set<std::string> shown;               // instruments that showed depth or traded
  std::map<std::string, std::string> traded; // last trade per instrument
  std::deque<std::string> log, story;
  std::uint64_t events = 0, trades = 0;

  void draw(const Json &snapshot, SimTime now) const {
    std::string screen = color ? "\x1b[H\x1b[2J\x1b[3J" : "\n";
    char line[512];
    std::snprintf(line, sizeof line, "%s%s%s   t = %.3f s   events %llu   trades %llu\n",
                  paint(kBold), title.c_str(), paint(kReset), static_cast<double>(now) / 1e9,
                  static_cast<unsigned long long>(events), static_cast<unsigned long long>(trades));
    screen += line;
    for (std::size_t i = 0; i < story.size(); ++i)
      screen += std::string(i + 1 == story.size() ? paint(kInverse) : paint(kDim)) + " > " +
                story[i] + " " + paint(kReset) + "\n";
    screen += "\n";
    for (const auto &i : snapshot["instruments"]) {
      const std::string name = i["instrument"];
      if (!wanted(name, filter, shown))
        continue;
      const auto t = traded.find(name);
      const std::string last = t == traded.end() ? "" : "   last trade " + t->second;
      std::snprintf(line, sizeof line, "%s%-24s%s [%s]%s%s%s\n", paint(kBold), name.c_str(),
                    paint(kReset), i["state"].get<std::string>().c_str(), paint(kYellow),
                    last.c_str(), paint(kReset));
      screen += line;
      std::snprintf(line, sizeof line, "%s  %9s %9s %12s | %-12s %-9s %-9s%s\n", paint(kDim),
                    "implied", "bid qty", "bid", "ask", "ask qty", "implied", paint(kReset));
      screen += line;
      const auto bids = side(i["bids"], i["implied_bids"], true, 3);
      const auto asks = side(i["asks"], i["implied_asks"], false, 3);
      for (std::size_t r = 0; r < std::max<std::size_t>({bids.size(), asks.size(), 1}); ++r) {
        const Row empty{"", "", ""};
        const auto &b = r < bids.size() ? bids[r] : empty;
        const auto &a = r < asks.size() ? asks[r] : empty;
        std::snprintf(line, sizeof line, "  %s%9s%s %s%9s %12s%s | %s%-12s %-9s%s %s%-9s%s\n",
                      paint(kCyan), b.implied.c_str(), paint(kReset), paint(kGreen),
                      b.quantity.c_str(), b.price.c_str(), paint(kReset), paint(kRed),
                      a.price.c_str(), a.quantity.c_str(), paint(kReset), paint(kCyan),
                      a.implied.c_str(), paint(kReset));
        screen += line;
      }
      screen += "\n";
    }
    screen += std::string(paint(kBold)) + "Recent events" + paint(kReset) + "\n";
    for (const auto &l : log)
      screen += "  " + l + "\n";
    std::fputs(screen.c_str(), stdout);
    std::fflush(stdout);
  }
};
} // namespace

int main(int argc, char **argv) try {
  std::string bundle_path = "scenarios/shared/bundle.json",
              scenario_path = "scenarios/marketlab/fx-triangle.json";
  std::optional<std::uint64_t> pace_ms, tick_ms;
  std::uint64_t beat_ms = 2500, seed = 1;
  bool step = false;
  std::optional<SimTime> duration;
  Screen screen;
  for (int i = 1; i < argc; ++i) {
    const bool value = i + 1 < argc;
    if (value && !std::strcmp(argv[i], "--scenario"))
      scenario_path = argv[++i];
    else if (value && !std::strcmp(argv[i], "--bundle"))
      bundle_path = argv[++i];
    else if (value && !std::strcmp(argv[i], "--pace"))
      pace_ms = std::stoull(argv[++i]);
    else if (value && !std::strcmp(argv[i], "--beat"))
      beat_ms = std::stoull(argv[++i]);
    else if (value && !std::strcmp(argv[i], "--tick"))
      tick_ms = std::stoull(argv[++i]);
    else if (value && !std::strcmp(argv[i], "--ms"))
      duration = static_cast<SimTime>(std::stoull(argv[++i])) * 1'000'000;
    else if (value && !std::strcmp(argv[i], "--filter")) {
      std::stringstream list(argv[++i]);
      for (std::string f; std::getline(list, f, ',');)
        screen.filter.push_back(f);
    } else if (value && !std::strcmp(argv[i], "--seed"))
      seed = std::stoull(argv[++i]);
    else if (!std::strcmp(argv[i], "--step"))
      step = true;
    else {
      std::fprintf(stderr, "usage: atlas-marketlab-watch [--scenario FILE] [--bundle FILE] "
                           "[--step] [--pace MS] [--beat MS] [--tick MS] [--ms DURATION] "
                           "[--filter A,B,...] [--seed N]\n");
      return 2;
    }
  }
  color = isatty(STDOUT_FILENO);
  const auto bundle = atlas::load_shared_bundle(bundle_path);
  if (!bundle)
    throw std::runtime_error("cannot load " + bundle_path + ": " + bundle.error().code);
  const auto &shared = *bundle.value();
  if (shared.configuration.v2)
    throw std::runtime_error("the watcher plays v1 marketlab-scenario/1 files only");
  auto scenario = load_scenario(scenario_path, *shared.foundation->catalog);
  // load_scenario has validated the file; read it again only for its captions.
  const auto file = Json::parse(std::ifstream(scenario_path));
  const auto beats = captions(file);
  // Default length: one second past the last scripted event.
  SimTime last_event = 0;
  for (const auto &e : scenario.events)
    last_event = std::max(last_event, e.time);
  const SimTime run_for = duration.value_or(last_event + 1'000'000'000);

  Exchange exchange(shared, bundle_path, seed, false, std::move(scenario));
  const bool busy = exchange.background();
  const std::uint64_t pace = pace_ms.value_or(busy ? 120 : 800);
  const SimTime tick = static_cast<SimTime>(tick_ms.value_or(busy ? 100 : 0)) * 1'000'000;
  screen.title = std::filesystem::path(scenario_path).stem().string();
  PublicView view(*shared.foundation->catalog);
  std::size_t next_beat = 0;
  std::optional<SimTime> beat; // the time of a beat not yet shown
  SimTime drawn = 0;
  const auto frame = [&](bool beat) {
    screen.draw(Json::parse(view.snapshot(false)), exchange.logical_time());
    drawn = exchange.logical_time();
    if (!beat)
      std::this_thread::sleep_for(std::chrono::milliseconds(pace));
    else if (step) {
      std::fputs("\n[Enter] next", stdout);
      std::fflush(stdout);
      for (int c = std::getchar(); c != '\n' && c != EOF;)
        c = std::getchar();
    } else
      std::this_thread::sleep_for(std::chrono::milliseconds(beat_ms));
  };
  for (auto &[id, endpoint] : exchange.endpoints())
    endpoint.feed = [&](const Packets &packets) {
      for (const auto &p : packets) {
        // Show a beat once time has moved past it, so every event at that time has published.
        if (beat && exchange.logical_time() > *beat) {
          beat.reset();
          if (pace)
            frame(true);
        }
        for (; next_beat < beats.size() && beats[next_beat].first <= exchange.logical_time();
             ++next_beat) {
          screen.story.push_back(beats[next_beat].second);
          beat = beats[next_beat].first;
        }
        while (screen.story.size() > 3)
          screen.story.pop_front();
        const auto out = view.apply(p, exchange.logical_time());
        bool visible = false;
        for (std::size_t from = 0; from < out.size();) {
          const auto to = std::min(out.find('\n', from), out.size());
          const auto event = Json::parse(out.substr(from, to - from));
          from = to + 1;
          ++screen.events;
          for (const auto &t : event["trades"]) {
            const std::string name = t["instrument"], fill = t["quantity"].get<std::string>() +
                                                             " @ " + t["price"].get<std::string>();
            screen.shown.insert(name);
            screen.traded[name] = fill;
            ++screen.trades;
            if (wanted(name, screen.filter, screen.shown)) {
              screen.log.push_back(std::string(paint(kYellow)) + "TRADE  " + name + "  " + fill +
                                   paint(kReset));
              visible = true;
            }
          }
          for (const auto &l : event["levels"]) {
            if (!l.contains("price"))
              continue; // a cleared book
            const std::string name = l["instrument"], quantity = l["quantity"];
            screen.shown.insert(name);
            if (!wanted(name, screen.filter, screen.shown))
              continue;
            screen.log.push_back(l["domain"].get<std::string>() + " " +
                                 l["side"].get<std::string>() + "  " + name + "  " +
                                 (quantity == "0" ? "level gone" : quantity) + " @ " +
                                 l["price"].get<std::string>());
            visible = true;
          }
          // The opening states of every instrument are noise; later changes are the story.
          if (exchange.logical_time() > 0)
            for (const auto &s : event["states"])
              if (wanted(s["instrument"], screen.filter, screen.shown)) {
                screen.log.push_back(std::string(paint(kBold)) + "STATE  " +
                                     s["instrument"].get<std::string>() + "  " +
                                     s["state"].get<std::string>() + paint(kReset));
                visible = true;
              }
          while (screen.log.size() > 6)
            screen.log.pop_front();
        }
        if (!pace || out.empty())
          continue;
        if (!beat && visible && exchange.logical_time() >= drawn + tick)
          frame(false);
      }
    };
  run_virtual(exchange, shared.configuration.run.bytes(), run_for);
  screen.title += " (sealed)";
  screen.draw(Json::parse(view.snapshot(false)), run_for);
  return 0;
} catch (const std::exception &e) {
  std::fprintf(stderr, "atlas-marketlab-watch: %s\n", e.what());
  return 1;
}
