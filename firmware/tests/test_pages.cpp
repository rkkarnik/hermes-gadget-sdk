// Pages (`pages on`) and time-of-day alarms (app_pages.cpp): turning the pages, what each one
// takes from the keys and the touchscreen, the stopwatch, the level, the return home, and the
// alarm actions, their storage and their ringing.
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "check.hpp"
#include "hg/app.hpp"
#include "hg/canvas.hpp"
#include "hg/touch.hpp"

using hg::json::Value;
using hg::Screen;
using Page = hg::App::Page;

namespace {

// A board's parts, with a clock the test moves. A send can move the clock too (`send_ms`).
struct TimerHal : hg::Display, hg::AudioIn, hg::AudioOut, hg::Transport, hg::Storage, hg::System {
  // System
  uint32_t clock = 1000;
  uint32_t send_ms = 0;  // each send takes this long, as on hardware (0: the clock stands still)
  uint32_t now_ms() override { return clock; }
  hg::WallTime wall;  // what wall_time() reports once wall_ok holds
  bool wall_ok = false;
  bool wall_time(hg::WallTime& out) override {
    if (!wall_ok) return false;
    out = wall;
    return true;
  }
  void random_bytes(uint8_t* out, size_t len) override {
    for (size_t i = 0; i < len; ++i) out[i] = static_cast<uint8_t>(i);
  }
  void log(hg::LogLevel, std::string_view) override {}

  // Transport
  std::vector<Value> sent;
  bool send_text(std::string_view text) override {
    clock += send_ms;
    Value v;
    if (hg::json::parse(text, v)) sent.push_back(v);
    return true;
  }
  bool send_binary(const uint8_t*, size_t) override {
    clock += send_ms;
    return true;
  }
  void connect(const std::string&, const std::string&) override {}
  void close() override {}

  // Storage
  std::map<std::string, std::string> kv;
  std::optional<std::string> get(std::string_view key) override {
    auto it = kv.find(std::string(key));
    if (it == kv.end()) return std::nullopt;
    return it->second;
  }
  bool set(std::string_view key, std::string_view value) override {
    kv[std::string(key)] = std::string(value);
    return true;
  }
  void erase(std::string_view key) override { kv.erase(std::string(key)); }

  // Display
  int width = 466, height = 466;
  bool round = true;
  std::vector<uint16_t> fb = std::vector<uint16_t>(466 * 466, 0);
  int brightness = -1;  // the last backlight level set: 0 while the screen sleeps
  hg::DisplayInfo info() const override {
    hg::DisplayInfo d;
    d.width = static_cast<uint16_t>(width);
    d.height = static_cast<uint16_t>(height);
    d.round = round;
    d.has_backlight = true;
    return d;
  }
  uint16_t* framebuffer() override { return fb.data(); }
  void flush(uint16_t, uint16_t) override {}
  void set_backlight(uint8_t percent) override { brightness = percent; }
  void panel(int w, int h, bool round_panel) {
    width = w;
    height = h;
    round = round_panel;
    fb.assign(static_cast<size_t>(w * h), 0);
  }
  uint16_t at(int x, int y) const { return fb[static_cast<size_t>(y * width + x)]; }

  // Mic
  bool mic_on = false;
  bool start(uint32_t) override { return mic_on = true; }
  void stop() override { mic_on = false; }

  // Speaker: every beep is one write. Like a port, it stays busy after end() until the
  // stream's audio has played: its length at the rate begin() opened it with.
  bool spk_open = false;
  uint32_t spk_rate = 16000, stream_samples = 0, playing_until = 0;
  size_t writes = 0, samples = 0;
  bool begin(uint32_t rate) override {
    spk_rate = rate;
    stream_samples = 0;
    return spk_open = true;
  }
  void write(const int16_t*, size_t n) override {
    ++writes;
    samples += n;
    stream_samples += static_cast<uint32_t>(n);
  }
  void end() override {
    spk_open = false;
    playing_until = clock + stream_samples * 1000 / spk_rate;
  }
  void abort() override {
    spk_open = false;
    playing_until = clock;
  }
  bool busy() const override { return spk_open || static_cast<int32_t>(playing_until - clock) > 0; }

  hg::Hal hal() {
    hg::Hal h;
    h.system = this;
    h.transport = this;
    h.storage = this;
    h.display = this;
    h.mic = this;
    h.speaker = this;
    return h;
  }

  const Value* last(const std::string& type) const {
    for (auto it = sent.rbegin(); it != sent.rend(); ++it)
      if ((*it)["type"].as_string() == type) return &*it;
    return nullptr;
  }
};

// A battery at 80 percent, not charging, for the battery strip.
struct TimerPower : hg::Power {
  std::optional<hg::PowerStatus> read() override {
    hg::PowerStatus p;
    p.battery_present = true;
    p.battery_percent = 80;
    p.external_power = false;
    p.charging = false;
    return p;
  }
  bool power_off() override { return false; }
};

// The last timer.done event the device sent.
const Value* timer_done(const TimerHal& f) {
  const Value* found = nullptr;
  for (const Value& v : f.sent)
    if (v["type"].as_string() == "event" && v["name"].as_string() == "timer.done") found = &v;
  return found;
}

struct Rig {
  TimerHal fake;
  TimerPower power;
  hg::Hal hal = fake.hal();
  hg::App app;
  int ids = 0;

  // A touch board: the screen stands in for the buttons.
  explicit Rig(bool touch = true) : app(hal, profile(touch)) { hal.power = &power; }

  static hg::DeviceProfile profile(bool touch) {
    hg::DeviceProfile p;
    p.board = "test-board";
    p.firmware = "1.2.3";
    p.default_server_url = "ws://hermes.local:8765/gadget";
    p.touch_screen = touch;
    if (touch) p.cancel_label = "Swipe down";
    return p;
  }

  void advance(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += 10) {
      fake.clock += 10;
      app.tick();
    }
  }

  // Like advance, but answers a ping each second, so the session stays up.
  void idle(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += 1000) {
      advance(std::min<uint32_t>(1000, ms - t));
      server(R"({"type":"ping"})");
    }
  }

  void server(const std::string& json) { app.on_transport_text(json); }

  // Boots, connects and is approved: the Ready screen.
  void online() {
    app.begin();
    app.on_network(true, "test-wifi");
    advance(1000);
    app.on_transport_open();
    server(R"({"type":"challenge","nonce":"bm9uY2U=","enrolled":false})");
    server(R"({"type":"welcome","session":"s1","heartbeat_s":20,"paired":true})");
  }

  // Calls a device action the way Hermes does; returns the action.result it sent.
  const Value* action(const std::string& name, const std::string& args = "{}") {
    server("{\"type\":\"action\",\"id\":\"t" + std::to_string(++ids) + "\",\"name\":\"" + name +
           "\",\"args\":" + args + "}");
    return fake.last("action.result");
  }

  // The `timer` object of status.
  Value timer_status() {
    Value s;
    hg::json::parse(app.status_json(), s);
    return Value(s["timer"]);
  }
};


// Tuesday, 1 December 2026 at 06:58.
constexpr hg::WallTime kTuesday{2026, 12, 1, 2, 6, 58, 0};

Rig paged() {
  return Rig();
}

}  // namespace

TEST("pages: off by default, the Ready screen is as before and takes no page dots") {
  Rig r;
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.advance(200);
  CHECK(!r.app.pages_on());
  CHECK_EQ(r.app.model().screen, Screen::Ready);
  CHECK_EQ(int(r.app.model().page_count), 0);
  CHECK_EQ(r.app.console("set pages maybe"), std::string("@error pages must be on or off"));
}

TEST("pages: on, the clock is home; a swipe turns to Hermes, the stopwatch, the level and round again") {
  Rig r;
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  CHECK_EQ(r.app.console("set pages on"), std::string("@ok pages"));
  r.advance(200);
  CHECK(r.app.page() == Page::Clock);
  CHECK_EQ(r.app.model().screen, Screen::Clock);
  CHECK_EQ(int(r.app.model().page_count), 4);
  hg::TouchGestures touch(r.app);
  auto swipe_left = [&] {  // right to left: the next page
    touch.update(true, 380, 233, r.fake.clock);
    r.advance(20);
    touch.update(true, 300, 236, r.fake.clock);
    r.advance(20);
    touch.update(true, 200, 238, r.fake.clock);
    r.advance(20);
    touch.update(false, 0, 0, r.fake.clock);
    r.advance(120);
  };
  swipe_left();
  CHECK(r.app.page() == Page::Hermes);
  CHECK_EQ(r.app.model().screen, Screen::Ready);
  swipe_left();
  CHECK(r.app.page() == Page::Stopwatch);
  CHECK_EQ(r.app.model().screen, Screen::Stopwatch);
  swipe_left();
  CHECK(r.app.page() == Page::Level);
  CHECK_EQ(r.app.model().screen, Screen::Level);
  swipe_left();
  CHECK(r.app.page() == Page::Clock);
  CHECK(!r.fake.mic_on);  // no swipe recorded anything
}

TEST("pages: holding the screen or TALK records only on the Hermes page") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.advance(200);
  hg::TouchGestures touch(r.app);
  touch.update(true, 233, 233, r.fake.clock);  // a long hold on the clock
  for (int i = 0; i < 80; ++i) {
    r.advance(10);
    touch.tick(r.fake.clock);
  }
  CHECK(!r.fake.mic_on);
  touch.update(false, 0, 0, r.fake.clock);
  r.advance(100);
  CHECK(r.app.page() == Page::Clock);  // a long hold is no tap: it leaves the page alone
  r.app.on_button(hg::Button::Talk, true);  // TALK on the clock opens the Hermes page without recording
  r.app.on_button(hg::Button::Talk, false);
  CHECK(r.app.page() == Page::Hermes);
  CHECK(!r.fake.mic_on);
  r.advance(500);  // past the double press
  touch.update(true, 233, 233, r.fake.clock);  // on the Hermes page a hold talks
  for (int i = 0; i < 30; ++i) {
    r.advance(10);
    touch.tick(r.fake.clock);
  }
  CHECK(r.fake.mic_on);
  touch.update(false, 0, 0, r.fake.clock);
}

TEST("pages: the stopwatch starts and stops with TALK, laps and resets with CANCEL, and runs on other pages") {
  Rig r(false);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.advance(200);
  r.app.show_page(Page::Stopwatch);
  CHECK_EQ(r.app.model().sw_time, std::string("0:00.0"));
  r.app.on_button(hg::Button::Talk, true);
  r.app.on_button(hg::Button::Talk, false);
  CHECK(!r.fake.mic_on);
  r.advance(1500);
  CHECK_EQ(r.app.stopwatch_ms(), uint32_t(1500));
  r.app.on_button(hg::Button::Cancel, true);  // a lap at 1.5 s
  r.app.on_button(hg::Button::Cancel, false);
  CHECK_EQ(r.app.stopwatch_laps().size(), size_t(1));
  r.app.show_page(Page::Clock);
  r.advance(2000);
  r.app.show_page(Page::Stopwatch);
  r.advance(100);
  // The face refreshes ten times a second: it shows 3.5 or 3.6 seconds here.
  CHECK(r.app.model().sw_time == "0:03.5" || r.app.model().sw_time == "0:03.6");
  CHECK(!r.app.model().sw_laps.empty());
  if (!r.app.model().sw_laps.empty()) CHECK_EQ(r.app.model().sw_laps[0], std::string("1  0:01.5"));
  r.app.on_button(hg::Button::Talk, true);  // stop
  r.app.on_button(hg::Button::Talk, false);
  r.advance(1000);
  CHECK_EQ(r.app.stopwatch_ms(), uint32_t(3600));
  r.app.on_button(hg::Button::Cancel, true);  // stopped: CANCEL resets
  r.app.on_button(hg::Button::Cancel, false);
  CHECK_EQ(r.app.stopwatch_ms(), uint32_t(0));
  CHECK(r.app.stopwatch_laps().empty());
}

TEST("pages: the Hermes page goes home to the clock after a minute idle; the stopwatch stays") {
  Rig r(false);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.app.show_page(Page::Hermes);
  r.idle(59000);
  CHECK(r.app.page() == Page::Hermes);
  r.idle(2000);
  CHECK(r.app.page() == Page::Clock);
  r.app.show_page(Page::Stopwatch);
  r.idle(120000);
  CHECK(r.app.page() == Page::Stopwatch);
}

TEST("pages: speech from Hermes while on the clock shows the Hermes page") {
  Rig r(false);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.advance(200);
  CHECK(r.app.page() == Page::Clock);
  r.server(R"({"type":"reply","text":"Your package arrived.","final":true})");
  r.advance(200);
  CHECK(r.app.page() == Page::Hermes);
}

TEST("pages: the clock shows a running timer's time left, and its arc, under the date") {
  Rig r(false);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.action("timer.start", R"({"seconds":90})");
  r.advance(200);
  CHECK_EQ(r.app.model().screen, Screen::Clock);
  CHECK_EQ(r.app.model().clock_alarm, std::string("Timer 1:30"));
  CHECK(r.app.model().timer_permille > 0);
}

TEST("pages: the level reads the tilt from the accelerometer and a tap takes it as level") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.app.show_page(Page::Level);
  for (int i = 0; i < 40; ++i) {
    r.app.on_motion(87, 0, 996);  // about 5 degrees about the y axis
    r.advance(50);
  }
  CHECK(r.app.model().level_x > 40 && r.app.model().level_x < 60);
  CHECK(std::abs(r.app.model().level_y) <= 2);
  r.app.page_tap();
  r.advance(200);
  CHECK(std::abs(r.app.model().level_x) <= 2);
  CHECK(r.app.model().level_zeroed);
}

TEST("alarms: set checks the time and days, survives a restart, and lists and cancels") {
  Rig r(false);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  const Value* res = r.action("alarm.set", R"({"time":"25:00"})");
  CHECK(res && !(*res)["ok"].as_bool());
  res = r.action("alarm.set", R"({"time":"07:00","days":"someday"})");
  CHECK(res && !(*res)["ok"].as_bool());
  res = r.action("alarm.set", R"({"time":"07:00","days":"weekdays","label":"Up"})");
  CHECK(res && (*res)["ok"].as_bool());
  if (res) CHECK_EQ((*res)["result"]["days"].as_string(), std::string("weekdays"));
  res = r.action("alarm.set", R"({"time":"6:30","days":"mon, wed"})");
  CHECK(res && (*res)["ok"].as_bool());
  if (res) CHECK_EQ((*res)["result"]["days"].as_string(), std::string("mon,wed"));
  CHECK(r.fake.kv.count("alarms") == 1);

  Rig again(false);  // a restart: the same storage
  again.fake.kv = r.fake.kv;
  again.online();
  CHECK_EQ(again.app.day_alarms().size(), size_t(2));
  res = again.action("alarm.list");
  if (res) CHECK_EQ((*res)["result"]["alarms"].size(), size_t(2));
  res = again.action("alarm.cancel", R"({"id":1})");
  CHECK(res && (*res)["ok"].as_bool());
  if (res) CHECK_EQ((*res)["result"]["removed"].as_int(), int64_t(1));
  CHECK_EQ(again.app.day_alarms().size(), size_t(1));
  res = again.action("alarm.cancel", R"({"all":true})");
  CHECK(again.app.day_alarms().empty());
}

TEST("alarms: one rings at its minute with ALARM and its label; a once alarm is then removed") {
  Rig r(false);
  r.fake.wall = kTuesday;  // 06:58
  r.fake.wall_ok = true;
  r.online();
  r.action("alarm.set", R"({"time":"06:59","label":"Leave"})");
  r.app.console("set pages on");
  r.advance(500);
  CHECK_EQ(r.app.model().clock_alarm, std::string("ALARM 06:59"));
  r.fake.wall.minute = 59;
  r.advance(500);
  CHECK_EQ(r.app.model().screen, Screen::Alarm);
  CHECK_EQ(r.app.model().headline, std::string("ALARM"));
  CHECK_EQ(r.app.model().detail, std::string("Leave"));
  CHECK(r.app.day_alarms().empty());
  r.app.on_button(hg::Button::Talk, true);  // a press stops it
  r.app.on_button(hg::Button::Talk, false);
  CHECK(r.app.model().screen != Screen::Alarm);
}

TEST("alarms: a weekday alarm does not ring on a Saturday, and stays") {
  Rig r(false);
  r.fake.wall = hg::WallTime{2026, 12, 5, 6, 6, 59, 0};  // Saturday 06:59
  r.fake.wall_ok = true;
  r.online();
  r.action("alarm.set", R"({"time":"07:00","days":"weekdays"})");
  r.advance(300);
  r.fake.wall.hour = 7;
  r.fake.wall.minute = 0;
  r.advance(500);
  CHECK(r.app.model().screen != Screen::Alarm);
  CHECK_EQ(r.app.day_alarms().size(), size_t(1));
}

TEST("status: a swipe down on the clock opens the sheet, a swipe up closes it, and a key closes it too") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.advance(200);
  hg::TouchGestures touch(r.app);
  auto swipe = [&](int dy) {
    touch.update(true, 233, 233, r.fake.clock);
    r.advance(20);
    touch.update(true, 234, 233 + dy / 2, r.fake.clock);
    r.advance(20);
    touch.update(true, 235, 233 + dy, r.fake.clock);
    r.advance(20);
    touch.update(false, 0, 0, r.fake.clock);
    r.advance(150);
  };
  swipe(120);  // down
  CHECK(r.app.status_open());
  CHECK_EQ(r.app.model().screen, Screen::Status);
  CHECK_EQ(r.app.model().st_link, std::string("HERMES CONNECTED"));
  swipe(-120);  // up
  CHECK(!r.app.status_open());
  CHECK_EQ(r.app.model().screen, Screen::Clock);
  swipe(120);
  CHECK(r.app.status_open());
  r.app.on_button(hg::Button::Cancel, true);  // a key closes it, and its release opens nothing
  r.app.on_button(hg::Button::Cancel, false);
  CHECK(!r.app.status_open());
  CHECK(!r.fake.mic_on);
}

TEST("status: it closes by itself 10 s after the last touch") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.app.show_page(Page::Level);
  r.app.open_status();
  r.idle(9000);
  CHECK(r.app.status_open());
  r.idle(2000);
  CHECK(!r.app.status_open());
  CHECK(r.app.page() == Page::Level);
}

TEST("status: a drag along the brightness slider applies it as it moves and saves it on lift") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.app.open_status();
  r.advance(200);
  CHECK(r.app.model().st_brightness >= 0);
  // Find the brightness slider's row: the first y from the middle down that hits slider 0.
  int bar_y = -1;
  for (int y = 200; y < 400 && bar_y < 0; ++y)
    if (r.app.status_slider_hit(233, y)) bar_y = y + 6;
  CHECK(bar_y > 0);
  hg::TouchGestures touch(r.app);
  touch.update(true, 233, bar_y, r.fake.clock);  // the middle: 50 percent
  r.advance(20);
  touch.update(true, 200, bar_y + 2, r.fake.clock);
  r.advance(20);
  touch.update(true, 150, bar_y + 3, r.fake.clock);
  r.advance(20);
  CHECK_EQ(r.app.model().st_active, int8_t(0));
  CHECK(r.fake.brightness > 0 && r.fake.brightness < 50);
  CHECK(r.fake.kv.count("brightness") == 0);  // not saved while the finger is down
  touch.update(false, 0, 0, r.fake.clock);
  r.advance(100);
  CHECK(r.fake.kv.count("brightness") == 1);
  CHECK(r.app.status_open());
  // A swipe up that starts on the slider closes the sheet and leaves the level alone.
  const std::string saved = r.fake.kv["brightness"];
  touch.update(true, 233, bar_y, r.fake.clock);
  r.advance(20);
  touch.update(true, 233, bar_y - 60, r.fake.clock);
  r.advance(20);
  touch.update(true, 233, bar_y - 120, r.fake.clock);
  r.advance(20);
  touch.update(false, 0, 0, r.fake.clock);
  r.advance(100);
  CHECK(!r.app.status_open());
  CHECK_EQ(r.fake.kv["brightness"], saved);
}

TEST("status: on the stopwatch a swipe down opens the sheet, and the CANCEL key still takes the lap") {
  Rig r(true);
  r.fake.wall = kTuesday;
  r.fake.wall_ok = true;
  r.online();
  r.app.console("set pages on");
  r.app.show_page(Page::Stopwatch);
  r.app.page_tap();  // start
  r.advance(500);
  r.app.on_button(hg::Button::Cancel, true);
  r.app.on_button(hg::Button::Cancel, false);
  CHECK_EQ(r.app.stopwatch_laps().size(), size_t(1));
  CHECK(!r.app.status_open());
  r.app.on_button(hg::Button::Cancel, true, true);  // a swipe down
  r.app.on_button(hg::Button::Cancel, false, true);
  CHECK(r.app.status_open());
  CHECK_EQ(r.app.stopwatch_laps().size(), size_t(1));
}
