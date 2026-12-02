// Pages and time-of-day alarms.
//
// Pages (the `pages` setting, off by default). With it on, the idle screen is one of four
// pages, turned with a sideways swipe (right to left for the next) and wrapping around:
//
//   Clock      home: the time, the date, and the next alarm or a running timer under them
//   Hermes     the usual Ready screen; the only page where a hold, a tap or the TALK key talks
//   Stopwatch  a tap or TALK starts and stops it; CANCEL (or a swipe down) takes a lap while it
//              runs and resets it when stopped
//   Level      the tilt in two axes; a tap or TALK takes the current tilt as level
//
// On the Clock page, TALK opens the Hermes page without recording. The Hermes and Level pages
// go back to the Clock after the `clock` rest (60 s when that setting is 0); the stopwatch stays.
// Questions, replies, alarms, cards and settings come up over any page as before, and a turn
// that starts (or speech Hermes sends) shows the Hermes page. The stopwatch and a running timer
// carry on whichever page is showing.
//
// Time-of-day alarms are device actions (alarm.set, alarm.list, alarm.cancel) Hermes calls, kept
// in storage under `alarms` so they survive a restart. At the minute they ring like a timer's
// alarm, headed ALARM with their label. One without days rings once and is then removed.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstring>

#include "hg/app.hpp"
#include "hg/font.hpp"
#include "hg/tones.hpp"

namespace hg {
namespace {

constexpr uint32_t kPageHomeMs = 60000;  // the Hermes and Level pages' return home with `clock 0`
constexpr size_t kMaxLaps = 99;
constexpr size_t kLapsShown = 3;
constexpr size_t kMaxAlarmLabelCols = 40;
constexpr uint32_t kStatusCloseMs = 10000;  // the status sheet closes this long after its last touch
constexpr uint32_t kLinkReadMs = 2000;       // the Wi-Fi link is read this often while it shows
constexpr const char* kDayNames[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};

std::string sw_text(uint32_t ms, bool tenths) {
  const unsigned t = ms / 100, s = ms / 1000, m = s / 60, h = m / 60;
  char buf[24];
  if (h > 0)
    std::snprintf(buf, sizeof(buf), "%u:%02u:%02u", h, m % 60, s % 60);
  else if (tenths)
    std::snprintf(buf, sizeof(buf), "%u:%02u.%u", m, s % 60, t % 10);
  else
    std::snprintf(buf, sizeof(buf), "%u:%02u", m, s % 60);
  return buf;
}

// "07:30" or "7:30" to hour and minute.
bool parse_hhmm(std::string_view s, uint8_t& hour, uint8_t& minute) {
  const size_t colon = s.find(':');
  if (colon == std::string_view::npos || colon == 0 || colon > 2 || s.size() != colon + 3) return false;
  int h = 0, m = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i == colon) continue;
    if (s[i] < '0' || s[i] > '9') return false;
    (i < colon ? h : m) = (i < colon ? h : m) * 10 + (s[i] - '0');
  }
  if (h > 23 || m > 59) return false;
  hour = static_cast<uint8_t>(h);
  minute = static_cast<uint8_t>(m);
  return true;
}

// "once", "daily", "weekdays", "weekends", or day names joined by commas ("mon,wed,fri").
bool parse_days(std::string_view s, uint8_t& days) {
  if (s.empty() || s == "once") return days = 0, true;
  if (s == "daily" || s == "every day") return days = 0x7F, true;
  if (s == "weekdays") return days = 0x3E, true;
  if (s == "weekends") return days = 0x41, true;
  uint8_t out = 0;
  size_t i = 0;
  while (i < s.size()) {
    size_t j = s.find(',', i);
    if (j == std::string_view::npos) j = s.size();
    std::string_view part = s.substr(i, j - i);
    while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
    while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
    if (part.size() < 3) return false;
    int found = -1;
    for (int d = 0; d < 7; ++d) {
      if (std::tolower(static_cast<unsigned char>(part[0])) == kDayNames[d][0] &&
          std::tolower(static_cast<unsigned char>(part[1])) == kDayNames[d][1] &&
          std::tolower(static_cast<unsigned char>(part[2])) == kDayNames[d][2])
        found = d;
    }
    if (found < 0) return false;
    out = static_cast<uint8_t>(out | (1u << found));
    i = j + 1;
  }
  if (!out) return false;
  days = out;
  return true;
}

std::string days_text(uint8_t days) {
  if (days == 0) return "once";
  if (days == 0x7F) return "daily";
  if (days == 0x3E) return "weekdays";
  if (days == 0x41) return "weekends";
  std::string out;
  for (int d = 0; d < 7; ++d) {
    if (!(days & (1u << d))) continue;
    if (!out.empty()) out += ',';
    out += kDayNames[d];
  }
  return out;
}

// The face's alarm line: 24-hour HH:MM, or 12-hour H:MM AM/PM (the clock itself leaves AM/PM off).
std::string alarm_time_text(uint8_t h, uint8_t m, bool h24) {
  char buf[16];
  if (h24) std::snprintf(buf, sizeof buf, "%02u:%02u", unsigned(h), unsigned(m));
  else std::snprintf(buf, sizeof buf, "%u:%02u %s", unsigned(h % 12 ? h % 12 : 12), unsigned(m), h < 12 ? "AM" : "PM");
  return buf;
}

std::string hhmm(uint8_t h, uint8_t m) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02u:%02u", static_cast<unsigned>(h), static_cast<unsigned>(m));
  return buf;
}

// Tenths of a degree of tilt for a gravity component against the one out of the screen.
int16_t tilt_tenths(int32_t along, int32_t out) {
  const double deg = std::atan2(static_cast<double>(along), static_cast<double>(std::max<int32_t>(1, out))) * (180.0 / 3.14159265358979323846);
  return static_cast<int16_t>(std::lround(std::clamp(deg, -90.0, 90.0) * 10.0));
}

}  // namespace

// --------------------------------------------------------------------------
// Pages

void App::load_pages_settings() {
  const bool on = setting("pages", "off") == "on";
  if (on != pages_) {
    pages_ = on;
    page_ = Page::Clock;
    page_since_ = now();
  }
}

bool App::page_showing() const { return pages_ && page_ != Page::Hermes && model_.page_count > 0; }

bool App::page_swipe_live() const {
  return pages_ && model_.page_count > 0 && mode_ == Mode::Idle && overlay_ == Overlay::None && !settings_open() &&
         !prompt_showing() && !alarm_;
}

void App::show_page(Page p) {
  page_ = p;
  page_since_ = now();
  if (ui_) ui_->invalidate();  // a page owns the whole panel: the next one repaints it all
  update_model();
}

void App::page_step(int dir) {
  const int n = kPageCount;
  show_page(static_cast<Page>((static_cast<int>(page_) + (dir < 0 ? n - 1 : 1)) % n));
}

uint32_t App::stopwatch_ms() const { return sw_accum_ + (sw_running_ ? now() - sw_start_ : 0); }

void App::page_tap() {
  page_since_ = now();
  switch (page_) {
    case Page::Stopwatch:
      if (sw_running_) {
        sw_accum_ += now() - sw_start_;
        sw_running_ = false;
      } else {
        sw_start_ = now();
        sw_running_ = true;
      }
      break;
    case Page::Level:
      level_zero_[0] = tilt_tenths(level_f_[0], level_f_[2]);
      level_zero_[1] = tilt_tenths(level_f_[1], level_f_[2]);
      level_zeroed_ = level_zero_[0] != 0 || level_zero_[1] != 0;
      set_hint_flash(tr(i18n::Msg::LevelZeroed));
      break;
    case Page::Clock:
      show_page(Page::Hermes);
      return;
    case Page::Hermes:
      break;
  }
  update_model();
}

bool App::page_button(Button button, bool pressed, bool touch) {
  if (!page_showing() || mode_ != Mode::Idle || prompt_showing()) return false;
  if (status_open_) {  // any key closes the sheet; its release does nothing after
    if (pressed && !touch) {
      close_status();
      status_key_closed_ = true;
    }
    return true;
  }
  if (status_key_closed_ && !pressed && !touch) {
    status_key_closed_ = false;
    return true;
  }
  if (button == Button::Talk) {
    if (pressed) page_tap();
    return true;
  }
  if (button == Button::Cancel) {
    if (pressed) return true;  // it acts on release, as CANCEL does elsewhere
    page_since_ = now();
    // A swipe down opens the status sheet on every page; the CANCEL key does too, except on the
    // stopwatch, where it takes the lap.
    if (touch || page_ != Page::Stopwatch) {
      open_status();
      return true;
    }
    if (page_ == Page::Stopwatch) {
      if (sw_running_) {
        if (sw_laps_.size() >= kMaxLaps) sw_laps_.erase(sw_laps_.begin());
        sw_laps_.push_back(stopwatch_ms());
      } else {
        sw_accum_ = 0;
        sw_laps_.clear();
      }
      update_model();
    }
    return true;
  }
  return false;
}

void App::pages_tick() {
  // The level reads a smoothed accelerometer: a quarter of each new sample.
  if (motion_seen_) {
    for (int i = 0; i < 3; ++i) level_f_[i] += (motion_[i] - level_f_[i]) / 4;
  }
  if (!pages_) return;
  if (mode_ != Mode::Idle) {
    if (status_open_) close_status();
    if (page_ != Page::Hermes) show_page(Page::Hermes);  // a turn, or speech Hermes sends
    return;
  }
  if (status_open_) {
    page_since_ = now();
    if (status_slider_ < 0 && static_cast<int32_t>(now() - status_at_) >= static_cast<int32_t>(kStatusCloseMs)) {
      close_status();
    } else if (link_info && static_cast<int32_t>(now() - link_at_) >= static_cast<int32_t>(kLinkReadMs)) {
      link_at_ = now();
      const json::Value l = link_info();
      link_joined_ = l["joined"].as_bool(false);
      link_ssid_ = std::string(l["ssid"].str_or(""));
      link_ip_ = std::string(l["ip"].str_or(""));
      link_rssi_ = static_cast<int>(l["rssi"].as_int(0));
    }
    return;
  }
  if (page_ != Page::Hermes && page_ != Page::Level) return;
  if (overlay_ != Overlay::None || settings_open() || prompt_showing() || alarm_) {
    page_since_ = now();
    return;
  }
  if (!reply_.empty() && static_cast<int32_t>(reply_until_ - now()) > 0) {
    page_since_ = now();  // a reply still being read keeps the Hermes page
    return;
  }
  const uint32_t home_ms = clock_after_ms_ ? clock_after_ms_ : kPageHomeMs;
  const uint32_t since = static_cast<int32_t>(page_since_ - activity_at_) >= 0 ? page_since_ : activity_at_;
  if (clock_showing_ || static_cast<int32_t>(now() - since) >= static_cast<int32_t>(home_ms)) show_page(Page::Clock);
}

void App::page_model(UiModel& m) {
  using i18n::Msg;
  m.page_count = kPageCount;
  m.page_index = static_cast<uint8_t>(page_);
  if (status_open_ && page_ != Page::Hermes) {
    status_model(m);
    return;
  }
  switch (page_) {
    case Page::Hermes:
      return;  // the Ready screen as it is
    case Page::Clock:
      if (!wall_valid_) return;  // no time yet: the Ready screen stands in
      clock_model(m);
      if (timer_running_) m.clock_alarm = tr(Msg::TimerLeft, {timer_left_text()});
      else m.clock_alarm = next_day_alarm_text();
      return;
    case Page::Stopwatch: {
      m.screen = Screen::Stopwatch;
      m.hero = false;
      const uint32_t ms = stopwatch_ms();
      m.sw_time = sw_text(ms, true);
      m.sw_running = sw_running_;
      m.sw_laps.clear();
      for (size_t i = 0; i < std::min(kLapsShown, sw_laps_.size()); ++i) {
        const size_t k = sw_laps_.size() - 1 - i;
        const uint32_t split = sw_laps_[k] - (k ? sw_laps_[k - 1] : 0);
        m.sw_laps.push_back(std::to_string(k + 1) + "  " + sw_text(split, true));
      }
      m.hint = !sw_running_ && ms == 0 ? std::string(tr(Msg::StopwatchReady)) : std::string();
      return;
    }
    case Page::Level: {
      m.screen = Screen::Level;
      m.hero = false;
      m.level_x = static_cast<int16_t>(tilt_tenths(level_f_[0], level_f_[2]) - level_zero_[0]);
      m.level_y = static_cast<int16_t>(tilt_tenths(level_f_[1], level_f_[2]) - level_zero_[1]);
      m.level_zeroed = level_zeroed_;
      m.hint.clear();
      return;
    }
  }
}

// --------------------------------------------------------------------------
// The status sheet

void App::open_status() {
  if (!pages_ || page_ == Page::Hermes) return;
  status_open_ = true;
  status_at_ = now();
  status_slider_ = -1;
  link_at_ = now() - kLinkReadMs;  // read the link on the next tick
  if (ui_) ui_->invalidate();
  update_model();
}

void App::close_status() {
  if (!status_open_) return;
  if (status_slider_ >= 0) status_lift();
  status_open_ = false;
  if (ui_) ui_->invalidate();
  update_model();
}

bool App::status_slider_hit(int x, int y) const {
  return status_open_ && ui_ && ui_->status_slider_at(model_, x, y) >= 0;
}

void App::status_slide(int x, int y) {
  if (!status_open_ || !ui_) return;
  status_at_ = now();
  if (status_slider_ < 0) status_slider_ = static_cast<int8_t>(ui_->status_slider_at(model_, x, y));
  if (status_slider_ < 0) return;
  // Steps of 5, as in the settings menu; never darker than 5 percent.
  int level = (ui_->status_slider_level(status_slider_, x) + 2) / 5 * 5;
  if (status_slider_ == 0) {
    level = std::max(5, level);
    if (level != brightness_) {
      brightness_ = static_cast<uint8_t>(level);
      apply_backlight();
    }
  } else if (hal_.speaker && level != volume_) {
    volume_ = static_cast<uint8_t>(level);
    hal_.speaker->set_volume(volume_);
  }
  update_model();
}

void App::status_lift() {
  const int slider = status_slider_;
  status_slider_ = -1;
  status_at_ = now();
  if (slider == 0) {
    console("set brightness " + std::to_string(brightness_));
  } else if (slider == 1) {
    console("set volume " + std::to_string(volume_));
    // A short tick at the new level, so the change can be heard.
    static constexpr Tone kTick[] = {{1320, 70, 0, 9000}};
    play_tones(kTick, 1);
  }
  update_model();
}

void App::status_model(UiModel& m) {
  m.screen = Screen::Status;
  m.hero = false;
  m.hint.clear();
  m.st_battery = -1;
  m.st_charging = false;
  if (const auto percent = display_battery_percent()) {
    m.st_battery = static_cast<int8_t>(std::min<int>(*percent, 100));
    m.st_charging = power_status_ && (power_status_->charging == true || power_status_->external_power == true);
  }
  if (link_joined_ && !link_ssid_.empty()) {
    m.st_wifi = link_ssid_;
    const int r = link_rssi_;
    m.st_bars = static_cast<uint8_t>(r >= -55 ? 4 : r >= -65 ? 3 : r >= -72 ? 2 : r >= -80 ? 1 : 0);
  } else {
    m.st_wifi = network_up_ ? network_detail_ : std::string("NO WI-FI");
    m.st_bars = 0;
  }
  std::string name = agent_name_;
  for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  m.st_link_ok = phase_ == Phase::Online && paired_;
  m.st_link = name + (m.st_link_ok                 ? " CONNECTED"
                      : phase_ == Phase::Online    ? " NOT PAIRED"
                      : network_up_                ? " CONNECTING"
                                                   : " OFFLINE");
  m.st_alarm = timer_running_ ? tr(i18n::Msg::TimerLeft, {timer_left_text()}) : next_day_alarm_text();
  const bool backlight = hal_.display && hal_.display->info().has_backlight;
  m.st_brightness = backlight ? static_cast<int8_t>(brightness_) : int8_t(-1);
  m.st_volume = hal_.speaker ? static_cast<int8_t>(volume_) : int8_t(-1);
  m.st_active = status_slider_;
  // The firmware and the address: what a glance at a misbehaving gadget wants first.
  m.st_small = profile_.firmware + (link_ip_.empty() ? std::string() : "  " + link_ip_);
}

// --------------------------------------------------------------------------
// Time-of-day alarms

void App::load_day_alarms() {
  day_alarms_.clear();
  json::Value v;
  if (!json::parse(setting("alarms", "[]"), v) || !v.is_array()) return;
  for (size_t i = 0; i < v.size() && day_alarms_.size() < kMaxDayAlarms; ++i) {
    const json::Value& a = v[i];
    DayAlarm d;
    if (!parse_hhmm(a["t"].str_or(""), d.hour, d.minute)) continue;
    d.days = static_cast<uint8_t>(a["d"].as_int(0) & 0x7F);
    d.label = std::string(a["l"].str_or(""));
    d.id = static_cast<uint32_t>(a["id"].as_int(0));
    if (!d.id) d.id = day_alarm_next_id_;
    day_alarm_next_id_ = std::max(day_alarm_next_id_, d.id + 1);
    day_alarms_.push_back(std::move(d));
  }
}

bool App::save_day_alarms() {
  json::Value v = json::Value::array();
  for (const auto& d : day_alarms_) {
    json::Value a = json::Value::object();
    a.set("id", static_cast<int64_t>(d.id)).set("t", hhmm(d.hour, d.minute)).set("d", static_cast<int64_t>(d.days)).set("l", d.label);
    v.push(std::move(a));
  }
  return hal_.storage && hal_.storage->set("alarms", v.dump());
}

json::Value App::day_alarms_value() const {
  json::Value list = json::Value::array();
  for (const auto& d : day_alarms_) {
    json::Value a = json::Value::object();
    a.set("id", static_cast<int64_t>(d.id)).set("time", hhmm(d.hour, d.minute)).set("days", days_text(d.days)).set("label", d.label);
    list.push(std::move(a));
  }
  return list;
}

std::string App::next_day_alarm_text() const {
  if (day_alarms_.empty() || !wall_valid_) return {};
  // Minutes from now to each alarm's next ring, within the coming week.
  const int now_min = wall_.hour * 60 + wall_.minute;
  int best = -1;
  const DayAlarm* next = nullptr;
  for (const auto& d : day_alarms_) {
    const int at = d.hour * 60 + d.minute;
    for (int ahead = 0; ahead < 8; ++ahead) {
      const int wd = (wall_.weekday + ahead) % 7;
      const int delta = ahead * 1440 + at - now_min;
      if (delta <= 0) continue;
      if (d.days && !(d.days & (1u << wd))) continue;
      if (best < 0 || delta < best) {
        best = delta;
        next = &d;
      }
      break;
    }
  }
  if (!next || best > 24 * 60) return {};  // only an alarm within the next day shows on the face
  return std::string(tr(i18n::Msg::AlarmDone)) + " " + alarm_time_text(next->hour, next->minute, clock_24h_);
}

void App::alarms_tick() {
  if (!wall_valid_ || day_alarms_.empty()) {
    last_alarm_minute_ = wall_valid_ ? wall_.hour * 60 + wall_.minute : -1;
    return;
  }
  const int minute = wall_.hour * 60 + wall_.minute;
  if (minute == last_alarm_minute_) return;
  const bool first = last_alarm_minute_ < 0;
  last_alarm_minute_ = minute;
  if (first) return;  // at boot: an alarm for this very minute has had its chance, or will next time
  bool removed = false;
  for (size_t i = 0; i < day_alarms_.size();) {
    const DayAlarm& d = day_alarms_[i];
    const bool today = !d.days || (d.days & (1u << (wall_.weekday % 7)));
    if (d.hour * 60 + d.minute != minute || !today) {
      ++i;
      continue;
    }
    timer_label_ = d.label;
    alarm_is_day_ = true;
    timer_due_ = true;  // timer_tick() starts the alarm once the device is free
    json::Value data = json::Value::object();
    data.set("label", d.label).set("time", hhmm(d.hour, d.minute));
    emit_event("alarm.ring", data, false);
    if (!d.days) {
      day_alarms_.erase(day_alarms_.begin() + static_cast<long>(i));
      removed = true;
    } else {
      ++i;
    }
  }
  if (removed) save_day_alarms();
}

void App::add_alarm_actions() {
  if (!hal_.display && !hal_.speaker) return;
  load_day_alarms();

  Action set;
  set.name = "alarm.set";
  set.description =
      "Set an alarm on the device for a time of day, in the device's local time (24-hour HH:MM). It rings and shows "
      "ALARM with the label at that minute, and survives a restart. `days` is 'once' (the default: the next time "
      "that clock time comes, then it is removed), 'daily', 'weekdays', 'weekends', or day names joined by commas "
      "such as 'mon,wed,fri'. At most 10 alarms.";
  {
    json::Value props = json::Value::object();
    json::Value t = json::Value::object();
    t.set("type", "string").set("pattern", "^[0-2]?[0-9]:[0-5][0-9]$").set("description", "Time of day, 24-hour HH:MM, e.g. '06:45'");
    props.set("time", t);
    json::Value days = json::Value::object();
    days.set("type", "string").set("description", "once, daily, weekdays, weekends, or e.g. 'mon,wed,fri'");
    props.set("days", days);
    json::Value label = json::Value::object();
    label.set("type", "string").set("maxLength", static_cast<int64_t>(kMaxAlarmLabelCols)).set("description", "Optional short name shown when it rings");
    props.set("label", label);
    json::Value req = json::Value::array();
    req.push("time");
    set.params.set("type", "object").set("properties", props).set("required", req);
  }
  set.handler = [this](const json::Value& args, json::Value& result, std::string& error) {
    DayAlarm d;
    if (!parse_hhmm(args["time"].str_or(""), d.hour, d.minute)) {
      error = "time must be HH:MM, 24-hour";
      return false;
    }
    if (!parse_days(args["days"].str_or("once"), d.days)) {
      error = "days must be once, daily, weekdays, weekends, or day names such as mon,wed,fri";
      return false;
    }
    if (day_alarms_.size() >= kMaxDayAlarms) {
      error = "the device holds at most 10 alarms; cancel one first";
      return false;
    }
    d.label = std::string(args["label"].str_or(""));
    d.label.resize(font::prefix(d.label, kMaxAlarmLabelCols));
    d.id = day_alarm_next_id_++;
    day_alarms_.push_back(d);
    if (!save_day_alarms()) {
      day_alarms_.pop_back();
      error = "the alarm could not be saved";
      return false;
    }
    update_model();
    result.set("id", static_cast<int64_t>(d.id)).set("time", hhmm(d.hour, d.minute)).set("days", days_text(d.days)).set("label", d.label);
    return true;
  };
  add_action(std::move(set));

  Action list;
  list.name = "alarm.list";
  list.description = "List the device's time-of-day alarms: id, time (HH:MM), days and label.";
  list.params.set("type", "object").set("properties", json::Value::object());
  list.handler = [this](const json::Value&, json::Value& result, std::string&) {
    result.set("alarms", day_alarms_value());
    return true;
  };
  add_action(std::move(list));

  Action cancel;
  cancel.name = "alarm.cancel";
  cancel.description = "Remove one time-of-day alarm by its id (from alarm.list or alarm.set), or all of them with all=true.";
  {
    json::Value props = json::Value::object();
    json::Value id = json::Value::object();
    id.set("type", "integer").set("minimum", static_cast<int64_t>(1)).set("description", "The alarm's id");
    props.set("id", id);
    json::Value all = json::Value::object();
    all.set("type", "boolean").set("description", "Remove every alarm");
    props.set("all", all);
    cancel.params.set("type", "object").set("properties", props);
  }
  cancel.handler = [this](const json::Value& args, json::Value& result, std::string& error) {
    size_t before = day_alarms_.size();
    if (args["all"].as_bool(false)) {
      day_alarms_.clear();
    } else if (args["id"].is_number()) {
      const uint32_t id = static_cast<uint32_t>(args["id"].as_int(0));
      day_alarms_.erase(std::remove_if(day_alarms_.begin(), day_alarms_.end(), [id](const DayAlarm& d) { return d.id == id; }),
                        day_alarms_.end());
    } else {
      error = "give an id, or all=true";
      return false;
    }
    if (day_alarms_.size() != before) save_day_alarms();
    update_model();
    result.set("removed", static_cast<int64_t>(before - day_alarms_.size())).set("alarms", day_alarms_value());
    return true;
  };
  add_action(std::move(cancel));
}

}  // namespace hg
