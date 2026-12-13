#pragma once
#include "RemoteTestCommands.h"

namespace remote_test {
// Only complete, size-checked frames become visible to ArduinoSerialInterface.
// Stop feeding while a frame is pending: one slot provides backpressure.
template<size_t MaxFrame>
class UsbMux {
  enum State { Idle, Text, BadLine, Low, High, Body, Skip } state = Idle;
  uint8_t frame[MaxFrame + 3];
  size_t used = 0, left = 0, pos = 0, end = 0;
  uint32_t last = 0;
public:
  char line[256];
  int available() const { return end - pos; }
  int peek() const { return available() ? frame[pos] : -1; }
  int read() { return available() ? frame[pos++] : -1; }
  void reset() { state = Idle; used = left = pos = end = 0; }

  bool feed(uint8_t c, uint32_t now) {
    if (now - last >= 1000 && state != BadLine) reset();
    last = now;
    switch (state) {
      case Idle:
        if (c == '<') { frame[0] = c; state = Low; }
        else if (isCommandStart(c)) { line[0] = c; used = 1; state = Text; }
        break;
      case Text:
      case BadLine:
        if (c == '\r' || c == '\n') {
          bool valid = state == Text;
          state = Idle;
          line[used] = 0;
          return valid;
        }
        if (c < 32 || c > 126 || used == sizeof(line) - 1) state = BadLine;
        else if (state == Text) line[used++] = c;
        break;
      case Low: frame[1] = c; state = High; break;
      case High:
        frame[2] = c;
        left = frame[1] | (size_t(c) << 8);
        used = 3;
        state = !left ? Idle : left > MaxFrame ? Skip : Body;
        break;
      case Body:
        frame[used++] = c;
        if (!--left) { pos = 0; end = used; state = Idle; }
        break;
      case Skip:
        if (!--left) state = Idle;
        break;
    }
    return false;
  }
};
}  // namespace remote_test
