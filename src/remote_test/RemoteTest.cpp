// SPDX-License-Identifier: GPL-3.0-or-later
// ============================================================================
// wadamesh remote-test controller — serial command surface for driving the
// touch UI from a host (screenshots, taps, typed text, navigation).
//
// Build: env LilyGo_TDeck_companion_radio_touch_remote (-D WADAMESH_REMOTE_TEST=1)
// Ported from SigurdOS's SIGURDOS_REMOTE_TEST controller; kept deliberately
// self-contained so upstream rebases only touch a few fenced hook lines.
//
// Output lines are prefixed "[rt] " so a host can parse them out of the normal
// boot/mesh chatter. Tagged requests have one terminal OK or ERR, including
// jobs that finish on a later loop pass.
//
// Screenshots reuse the wadamesh DOC_CAPTURE streamer (16-bit BMP framed by
// <<<WMSHOT ...>>> / <<<WMEND>>>) via the UITask::remoteShotSetBuffer shim,
// so the host toolchain is the same one scripts/doc/capture.py already uses.
// ============================================================================
#include "RemoteTest.h"

#if defined(WADAMESH_REMOTE_TEST) && WADAMESH_REMOTE_TEST

#include <Arduino.h>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp_rom_crc.h>
#include <lvgl.h>

#include "MyMesh.h"
#include "UsbMux.h"
#include <helpers/BaseSerialInterface.h>
extern volatile bool g_usb_files_owns_serial;
#include "UITask.h"


namespace remote_test {
namespace {

// ── tunables ───────────────────────────────────────────────────────────────
constexpr uint32_t kTapDefaultHoldMs   = 80;
constexpr uint16_t kTapMaxHoldMs       = 4000;
constexpr uint8_t  kTypeCharsPerPass   = 3;
constexpr int      kTreeMaxDepth       = 8;
constexpr int      kTreeMaxNodes       = 160;

UITask* s_ui   = nullptr;
MyMesh* s_mesh = nullptr;

UsbMux<MAX_FRAME_SIZE> mux;
class CompanionStream : public Stream {
 public:
  Stream* port = nullptr;
  int available() override { return mux.available(); }
  int peek() override { return mux.peek(); }
  int read() override { return mux.read(); }
  void flush() override { port->flush(); }
  size_t write(uint8_t b) override { return port->write(b); }
  size_t write(const uint8_t* bytes, size_t n) override { return port->write(bytes, n); }
} binary;

bool ownsPort() {
  return s_ui && s_mesh && !g_usb_files_owns_serial && !s_mesh->remoteRescueActive();
}

struct TapJob {
  bool active = false;
  int16_t x, y;
  bool pressed, sampled;
  uint32_t started;
  uint16_t hold;
};
TapJob s_tap;

struct TypeJob {
  bool     active;
  char     text[200];
  size_t   len;
  size_t   pos;
  uint32_t last_ms;
};
TypeJob s_type = {};

// ── small helpers ──────────────────────────────────────────────────────────
const char* className(const lv_obj_t* obj) {
  if (!obj) return "?";
  if (lv_obj_check_type(obj, &lv_label_class))        return "label";
  if (lv_obj_check_type(obj, &lv_btn_class))          return "btn";
  if (lv_obj_check_type(obj, &lv_btnmatrix_class))    return "btnmatrix";
  if (lv_obj_check_type(obj, &lv_textarea_class))     return "textarea";
  if (lv_obj_check_type(obj, &lv_keyboard_class))     return "keyboard";
  if (lv_obj_check_type(obj, &lv_img_class))          return "img";
  if (lv_obj_check_type(obj, &lv_tabview_class))      return "tabview";
  if (lv_obj_check_type(obj, &lv_slider_class))       return "slider";
  if (lv_obj_check_type(obj, &lv_switch_class))       return "switch";
  if (lv_obj_check_type(obj, &lv_checkbox_class))     return "checkbox";
  if (lv_obj_check_type(obj, &lv_dropdown_class))     return "dropdown";
  if (lv_obj_check_type(obj, &lv_roller_class))       return "roller";
  if (lv_obj_check_type(obj, &lv_bar_class))          return "bar";
  if (lv_obj_check_type(obj, &lv_chart_class))        return "chart";
  if (lv_obj_check_type(obj, &lv_msgbox_class))       return "msgbox";
  if (lv_obj_check_type(obj, &lv_list_class))         return "list";
  if (lv_obj_check_type(obj, &lv_obj_class))          return "obj";
  return "other";
}

lv_obj_t* findTabview() {
  lv_obj_t* root = lv_scr_act();
  if (!root) return nullptr;
  // The app's tabview is a direct child of the screen; tolerate one wrapper
  // layer on boards that add one.
  const uint32_t n = lv_obj_get_child_cnt(root);
  for (uint32_t i = 0; i < n; ++i) {
    lv_obj_t* c = lv_obj_get_child(root, i);
    if (c && lv_obj_check_type(c, &lv_tabview_class)) return c;
  }
  for (uint32_t i = 0; i < n; ++i) {
    lv_obj_t* c = lv_obj_get_child(root, i);
    if (!c) continue;
    const uint32_t m = lv_obj_get_child_cnt(c);
    for (uint32_t j = 0; j < m; ++j) {
      lv_obj_t* g = lv_obj_get_child(c, j);
      if (g && lv_obj_check_type(g, &lv_tabview_class)) return g;
    }
  }
  return nullptr;
}

int tabCount() {
  lv_obj_t* tv = findTabview();
  if (!tv) return 0;
  lv_obj_t* content = lv_tabview_get_content(tv);
  return content ? static_cast<int>(lv_obj_get_child_cnt(content)) : 0;
}

int tabIndex() {
  lv_obj_t* tv = findTabview();
  return tv ? static_cast<int>(lv_tabview_get_tab_act(tv)) : -1;
}

const char* tabName(int idx, int count) {
  if (idx < 0) return "?";
  if (idx == 0) return "chats";
  if (idx == 1) return "contacts";
  if (idx == 2) return "home";
  if (idx == 3) return "map";
  if (count == 6 && idx == 4) return "sensors";
  if (count > 0 && idx == count - 1) return "settings";
  return "other";
}

// ── output ─────────────────────────────────────────────────────────────────
// There is only one outstanding job. A busy reply must not replace its ID.
char request[17] = {};
bool rejected = false;

void report(bool error, const char* fmt, ...) {
  if (error) rejected = true;
  if (!ownsPort()) return;
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (*request) Serial.printf("[rt] %s %s %s\n", request, error ? "ERR" : "DATA", buf);
  else Serial.printf("[rt] %s%s\n", error ? "ERR " : "", buf);
}
#define out(...) report(false, __VA_ARGS__)
#define fail(...) report(true, __VA_ARGS__)

void finish() {
  if (*request && !rejected && ownsPort()) Serial.printf("[rt] %s OK\n", request);
  request[0] = 0;
}

void startTap(int16_t x, int16_t y, uint16_t hold_ms) {
  s_tap.active = true;
  s_tap.x = x;
  s_tap.y = y;
  s_tap.hold = hold_ms ? hold_ms : kTapDefaultHoldMs;
  s_tap.pressed = true;
  s_tap.sampled = false;
  s_tap.started = millis();
}

void serviceTap(uint32_t now) {
  if (!s_tap.active) return;
  if (!s_tap.sampled) {
    if (now - s_tap.started < 1500) return;
    s_tap.active = false;
    fail("tap: UI did not sample pointer");
    finish();
  } else if (!s_tap.pressed) {
    s_tap.active = false;
    out("tap %d %d done", s_tap.x, s_tap.y);
    finish();
  } else if (now - s_tap.started >= s_tap.hold) {
    s_tap.pressed = false;
    s_tap.sampled = false;
    s_tap.started = now;
  }
}

void startType(const char* text) {
  size_t n = strlen(text);
  if (!n || n >= sizeof(s_type.text)) { fail("type: expected 1..199 printable ASCII bytes"); return; }
  memcpy(s_type.text, text, n + 1);
  s_type.len = n;
  s_type.pos = s_type.last_ms = 0;
  s_type.active = true;
  out("type %u chars", static_cast<unsigned>(n));
}

void serviceType(uint32_t now) {
  if (!s_type.active) return;
  if (s_type.last_ms && now - s_type.last_ms < 15) return;
  s_type.last_ms = now;
  for (uint8_t i = 0; i < kTypeCharsPerPass && s_type.pos < s_type.len; ++i) {
    if (!s_ui->remoteKey(s_type.text[s_type.pos])) {
      s_type.active = false;
      fail("type: keyboard unavailable after %u chars", unsigned(s_type.pos));
      finish();
      return;
    }
    ++s_type.pos;
  }
  if (s_type.pos >= s_type.len) {
    s_type.active = false;
    out("type done");
    finish();
  }
}

void printTree(lv_obj_t* obj, int depth, int* budget) {
  if (!obj || !budget || *budget <= 0 || depth > kTreeMaxDepth) return;
  --*budget;
  out("tree %*s%s %d,%d %dx%d%s%s", depth * 2, "",
                className(obj), static_cast<int>(lv_obj_get_x(obj)),
                static_cast<int>(lv_obj_get_y(obj)),
                static_cast<int>(lv_obj_get_width(obj)),
                static_cast<int>(lv_obj_get_height(obj)),
                lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) ? " hidden" : "",
                lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE) ? " clickable" : "");
  const uint32_t n = lv_obj_get_child_cnt(obj);
  for (uint32_t i = 0; i < n; ++i) printTree(lv_obj_get_child(obj, i), depth + 1, budget);
}

// ── commands ───────────────────────────────────────────────────────────────
void cmdHelp() {
  out("commands: help ping screen nav tab back tap key type status tree widgets capture setrf display lock unlock wake reboot version");
  out("nav <0..N|chats|contacts|home|map|sensors|settings>");
  out("tap <x> <y> [hold_ms]   key <enter|backspace|esc|tab|up|down|left|right|space|delete>");
  out("type <ascii text>       capture [name]  -> 16-bit BMP (WMSHOT)");
  out("setrf <freq_mhz> <bw_khz> <sf> <cr> <dbm>");
}

void cmdNav(char* args) {
  char* tok = nextToken(&args);
  if (!tok) { fail("nav: need index or name"); return; }
  const int count = tabCount();
  if (count <= 0) { fail("nav: no tabview"); return; }
  int idx = -1;
  uint32_t v = 0;
  if (parseU32(tok, &v) && v < static_cast<uint32_t>(count)) {
    idx = static_cast<int>(v);
  } else if (strcmp(tok, "chats") == 0) {
    idx = 0;
  } else if (strcmp(tok, "contacts") == 0) {
    idx = 1;
  } else if (strcmp(tok, "home") == 0) {
    idx = 2;
  } else if (strcmp(tok, "map") == 0) {
    idx = 3;
  } else if (strcmp(tok, "sensors") == 0) {
    idx = (count == 6) ? 4 : -1;
  } else if (strcmp(tok, "settings") == 0) {
    idx = count - 1;
  }
  if (idx < 0 || idx >= count) { fail("nav: unknown target (count=%d)", count); return; }
  if (!s_ui->remoteSelectTab(idx)) { fail("nav: switch failed"); return; }
  out("nav %d %s", idx, tabName(idx, count));
}

void cmdTab(char* args) {
  char* tok = nextToken(&args);
  const int count = tabCount();
  if (count <= 0) { fail("tab: no tabview"); return; }
  int cur = tabIndex();
  if (!tok || strcmp(tok, "next") == 0) cur = (cur + 1) % count;
  else if (strcmp(tok, "prev") == 0 || strcmp(tok, "previous") == 0) cur = (cur + count - 1) % count;
  else { fail("tab: next|prev"); return; }
  if (!s_ui->remoteSelectTab(cur)) { fail("tab: switch failed"); return; }
  out("nav %d %s", cur, tabName(cur, count));
}

void cmdKey(char* args) {
  char* tok = nextToken(&args);
  if (!tok) { fail("key: need a name"); return; }
  int code = -1;
  if (strcmp(tok, "enter") == 0 || strcmp(tok, "return") == 0) code = 0x0D;
  else if (strcmp(tok, "backspace") == 0) code = 0x08;
  else if (strcmp(tok, "delete") == 0 || strcmp(tok, "del") == 0) code = 0x7F;
  else if (strcmp(tok, "esc") == 0 || strcmp(tok, "escape") == 0) code = LV_KEY_ESC;
  else if (strcmp(tok, "tab") == 0) code = LV_KEY_NEXT;
  else if (strcmp(tok, "up") == 0) code = LV_KEY_UP;
  else if (strcmp(tok, "down") == 0) code = LV_KEY_DOWN;
  else if (strcmp(tok, "left") == 0) code = LV_KEY_LEFT;
  else if (strcmp(tok, "right") == 0) code = LV_KEY_RIGHT;
  else if (strcmp(tok, "space") == 0) code = ' ';
  else if (tok[1] == '\0') code = static_cast<unsigned char>(tok[0]);
  if (code < 0) { fail("key: unknown '%s'", tok); return; }
  if (!s_ui->remoteKey(code)) { fail("key: keyboard unavailable"); return; }
  out("key %s", tok);
}

void cmdStatus() {
  const int count = tabCount();
  const int idx   = tabIndex();
  const NodePrefs* prefs = s_mesh->getNodePrefs();
  if (!prefs) { fail("status: no prefs"); return; }
  out("status uptime_ms=%lu heap=%u psram_free=%u tab=%d name=%s tabs=%d off=%d locked=%d",
      static_cast<unsigned long>(millis()),
      static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
      idx, tabName(idx, count), count,
      s_ui->isScreenOff() ? 1 : 0, s_ui->isManualLock() ? 1 : 0);
  out("radio freq=%.9g bw=%.9g sf=%u cr=%u tx=%d airtime=%.2f",
      prefs->freq, prefs->bw, static_cast<unsigned>(prefs->sf),
      static_cast<unsigned>(prefs->cr), static_cast<int>(prefs->tx_power_dbm),
      prefs->airtime_factor);
}

// MeshCore's setParams/setTxPower discard RadioLib errors. Use its T-Deck
// device directly, keeping the same RX timing bookkeeping under the SPI lock.
bool applyRadio(const RadioSettings& cfg) {
  radio_driver.radioAcquire();
  const auto symbols = radio_driver.preambleLengthForSF(cfg.sf);
  bool ok = radio.setFrequency(cfg.freq) == RADIOLIB_ERR_NONE &&
            radio.setSpreadingFactor(cfg.sf) == RADIOLIB_ERR_NONE &&
            radio.setBandwidth(cfg.bw) == RADIOLIB_ERR_NONE &&
            radio.setCodingRate(cfg.cr) == RADIOLIB_ERR_NONE &&
            radio.setPreambleLength(symbols) == RADIOLIB_ERR_NONE &&
            radio.setOutputPower(cfg.power) == RADIOLIB_ERR_NONE;
  if (ok) {
    auto pm = radio_driver.calcMaxPacketMillis(cfg.sf, cfg.bw, cfg.cr, symbols);
    radio.setPreambleMillis(pm.preambleMillis);
    radio.setMaxPayloadMillis(pm.payloadMillis);
  }
  radio_driver.radioRelease();
  return ok;
}

void cmdSetrf(char* args) {
  RadioSettings cfg;
  if (!parseRadio(args, MAX_LORA_TX_POWER, cfg)) { fail("setrf: invalid settings"); return; }
  NodePrefs* prefs = s_mesh->getNodePrefs();
  if (!prefs) { fail("setrf: no prefs"); return; }
  const RadioSettings old{prefs->freq, prefs->bw, prefs->sf, prefs->cr, prefs->tx_power_dbm};
  auto assign = [prefs](const RadioSettings& x) {
    prefs->freq = x.freq;
    prefs->bw = x.bw;
    prefs->sf = x.sf;
    prefs->cr = x.cr;
    prefs->tx_power_dbm = x.power;
  };
  if (applyRadio(cfg)) {
    assign(cfg);
    if (s_mesh->savePrefs()) {
      out("radio freq=%.9g bw=%.9g sf=%u cr=%u tx=%d", prefs->freq, prefs->bw,
          unsigned(prefs->sf), unsigned(prefs->cr), int(prefs->tx_power_dbm));
      return;
    }
    assign(old);
  }
  const bool restored = applyRadio(old);
  fail("setrf: apply/save failed; radio rollback %s", restored ? "ok" : "failed");
}

void cmdCapture(char* args) {
  char* name = nextToken(&args);
  const char* shot = (name && *name) ? name : "rt";
  if (nextToken(&args) || strlen(shot) > 64 || shot[0] == '.' ||
      strspn(shot, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != strlen(shot)) {
    fail("capture: invalid name"); return;
  }
  const int W = lv_disp_get_hor_res(nullptr);
  const int H = lv_disp_get_ver_res(nullptr);
  if (W <= 0 || H <= 0) { fail("capture: bad display"); return; }

  // Reuse the firmware's own screenshot mirror: arming this buffer makes the
  // LVGL flush callback also copy every flushed area into it, so a forced full
  // redraw yields the composited screen (layers included).
  lv_color_t* buf = (lv_color_t*)heap_caps_malloc((size_t)W * H * sizeof(lv_color_t),
                                                 MALLOC_CAP_SPIRAM);
  if (!buf) buf = (lv_color_t*)malloc((size_t)W * H * sizeof(lv_color_t));
  if (!buf) { fail("capture: no buffer"); return; }

  s_ui->remoteShotSetBuffer(buf, W, H);
  lv_obj_invalidate(lv_scr_act());
  lv_obj_invalidate(lv_layer_top());
  lv_obj_invalidate(lv_layer_sys());
  lv_refr_now(nullptr);
  s_ui->remoteShotSetBuffer(nullptr, 0, 0);

  // 16-bit BMP (BI_BITFIELDS, RGB565), rows bottom-up — same framing the
  // upstream DOC_CAPTURE tooling (scripts/doc/capture.py) already understands.
  const uint32_t row_bytes = ((uint32_t)(W * 16 + 31) / 32) * 4;
  const uint32_t img_bytes = row_bytes * (uint32_t)H;
  const uint32_t total     = 66u + img_bytes;
  uint8_t hdr[66];
  memset(hdr, 0, sizeof hdr);
  auto p16 = [&](int o, uint16_t v) { hdr[o] = v & 0xFF; hdr[o + 1] = v >> 8; };
  auto p32 = [&](int o, uint32_t v) {
    hdr[o] = v & 0xFF; hdr[o + 1] = (v >> 8) & 0xFF;
    hdr[o + 2] = (v >> 16) & 0xFF; hdr[o + 3] = (v >> 24) & 0xFF;
  };
  hdr[0] = 'B'; hdr[1] = 'M';
  p32(2, total); p32(10, 66); p32(14, 40);
  p32(18, (uint32_t)W); p32(22, (uint32_t)H);
  p16(26, 1); p16(28, 16); p32(30, 3); p32(34, img_bytes);
  p32(38, 2835); p32(42, 2835);
  p32(54, 0x0000F800); p32(58, 0x000007E0); p32(62, 0x0000001F);

  out("capture begin name=%s w=%d h=%d bytes=%u", shot, W, H, static_cast<unsigned>(total));
  Serial.printf("\n<<<WMSHOT name=%s w=%d h=%d bytes=%u>>>\n", shot, W, H,
                static_cast<unsigned>(total));
  uint32_t crc = esp_rom_crc32_le(0, hdr, sizeof hdr);
  Serial.write(hdr, sizeof hdr);
  static const uint8_t pad[4] = {0, 0, 0, 0};
  const uint32_t pad_n = row_bytes - (uint32_t)W * 2u;
  for (int y = H - 1; y >= 0; --y) {
    const auto* row = (const uint8_t*)(buf + (size_t)y * W);
    crc = esp_rom_crc32_le(crc, row, W * 2u);
    if (pad_n) crc = esp_rom_crc32_le(crc, pad, pad_n);
    Serial.write(row, (size_t)W * 2u);
    if (pad_n) Serial.write(pad, pad_n);
    if ((y & 0x0F) == 0) esp_task_wdt_reset();
  }
  Serial.print("\n<<<WMEND>>>\n");
  Serial.flush();
  free(buf);
  out("capture end name=%s crc32=%08lx", shot, (unsigned long)crc);
}

void dispatch(char* line) {
  CommandLine cmd = {};
  const ParseResult r = parseLine(line, &cmd);
  if (r == ParseResult::Empty || r == ParseResult::NotACmd) { fail("invalid command"); return; }
  if (r == ParseResult::TooLong) { fail("err: line too long"); return; }
  if (!isKnownCommand(cmd.command)) { fail("err: unknown cmd '%s' (try help)", cmd.command); return; }

  const char* c = cmd.command;
  char* args = cmd.args;
  if (strcmp(c, "help") == 0 || strcmp(c, "?") == 0) cmdHelp();
  else if (strcmp(c, "ping") == 0) out("pong %lu", static_cast<unsigned long>(millis()));
  else if (strcmp(c, "version") == 0) out("wadamesh-remote " __DATE__ " " __TIME__);
  else if (strcmp(c, "screen") == 0) {
    const int count = tabCount();
    const int idx   = tabIndex();
    out("screen tab=%d name=%s tabs=%d off=%d locked=%d", idx, tabName(idx, count), count,
        s_ui->isScreenOff() ? 1 : 0, s_ui->isManualLock() ? 1 : 0);
  } else if (strcmp(c, "nav") == 0 || strcmp(c, "navigate") == 0) cmdNav(args);
  else if (strcmp(c, "tab") == 0) cmdTab(args);
  else if (strcmp(c, "back") == 0) {
    if (tabCount() > 0 && s_ui->remoteSelectTab(2)) out("nav 2 home");
    else fail("back: failed");
  } else if (strcmp(c, "tap") == 0) {
    char* xs = nextToken(&args);
    char* ys = nextToken(&args);
    char* hs = nextToken(&args);
    uint32_t x = 0, y = 0, hold = 0;
    if (!parseU32(xs ? xs : "", &x) || !parseU32(ys ? ys : "", &y)) {
      fail("tap: <x> <y> [hold_ms]");
      return;
    }
    if (hs && !parseU32(hs, &hold, kTapMaxHoldMs)) { fail("tap: bad hold"); return; }
    if (x >= lv_disp_get_hor_res(nullptr) || y >= lv_disp_get_ver_res(nullptr) || nextToken(&args)) {
      fail("tap: invalid coordinates or extra argument"); return;
    }
    startTap(static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<uint16_t>(hold));
  } else if (strcmp(c, "key") == 0 || strcmp(c, "press") == 0) cmdKey(args);
  else if (strcmp(c, "type") == 0 || strcmp(c, "text") == 0) startType(args);
  else if (strcmp(c, "status") == 0 || strcmp(c, "info") == 0) cmdStatus();
  else if (strcmp(c, "tree") == 0 || strcmp(c, "widgets") == 0) {
    int budget = kTreeMaxNodes;
    printTree(lv_scr_act(), 0, &budget);
    out("tree end nodes=%d", kTreeMaxNodes - budget);
  } else if (strcmp(c, "capture") == 0 || strcmp(c, "snapshot") == 0) {
    cmdCapture(args);
  } else if (strcmp(c, "setrf") == 0) cmdSetrf(args);
  else if (strcmp(c, "display") == 0) {
    char* tok = nextToken(&args);
    if (!tok) { fail("display: on|off"); return; }
    if (strcmp(tok, "on") == 0) { s_ui->wakeScreen(); out("display on"); }
    else if (strcmp(tok, "off") == 0) { s_ui->sleepScreen(); out("display off"); }
    else fail("display: on|off");
  } else if (strcmp(c, "lock") == 0) { s_ui->lockScreen(); out("locked"); }
  else if (strcmp(c, "unlock") == 0) { s_ui->unlockScreen(); out("unlocked"); }
  else if (strcmp(c, "wake") == 0) { s_ui->wakeScreen(); out("awake"); }
  else if (strcmp(c, "reboot") == 0 || strcmp(c, "restart") == 0) {
    out("rebooting");
    finish();  // acknowledgement of acceptance, not of the next boot
    Serial.flush();
    delay(120);
    ESP.restart();
  }
}

// ── serial input ───────────────────────────────────────────────────────────
void execute(char* line) {
  const char* tag = "";
  if (!strncmp(line, "rt ", 3)) {
    line += 3;
    if (strspn(line, "0123456789abcdef") != 16 || line[16] != ' ') return;
    tag = line;
    line[16] = 0;
    line += 17;
  }
  if (s_tap.active || s_type.active) {
    if (*tag) Serial.printf("[rt] %s ERR busy\n", tag);
    else Serial.println("[rt] ERR busy");
    return;
  }
  strcpy(request, tag);
  rejected = false;
  dispatch(line);
  if (!s_tap.active && !s_type.active) finish();
}

void pollSerial() {
  for (int i = 0; i < 512 && !mux.available() && ownsPort(); ++i) {
    if (!binary.port || !binary.port->available()) break;
    int b = binary.port->read();
    if (b < 0) break;
    if (mux.feed(b, millis())) { execute(mux.line); break; }
  }
}

}  // namespace

bool readTap(int16_t& x, int16_t& y, bool& pressed) {
  if (!ownsPort() || !s_tap.active) return false;
  x = s_tap.x;
  y = s_tap.y;
  pressed = s_tap.pressed;
  if (!s_tap.sampled) s_tap.started = millis();
  s_tap.sampled = true;
  return true;
}

Stream& companion(Stream& port) {
  binary.port = &port;
  mux.reset();
  return binary;
}

void begin(UITask* ui, MyMesh* mesh) {
  s_ui   = ui;
  s_mesh = mesh;
  if (!ownsPort()) return;
  out("ready build=" __DATE__ " " __TIME__);
  out("type 'help' for commands");
}

void loop() {
  if (!ownsPort()) {
    mux.reset();
    request[0] = 0;
    s_tap.active = s_type.active = false;
    return;
  }
  pollSerial();
  if (!ownsPort()) return;
  const uint32_t now = millis();
  serviceTap(now);
  serviceType(now);
}

}  // namespace remote_test

#endif  // WADAMESH_REMOTE_TEST