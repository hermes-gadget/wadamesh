#include "remote_test/UsbMux.h"
#include <cassert>
#include <string>
#include <vector>
using namespace remote_test;
int main() {
  const std::string frame("<\x06\0A\r\n<\0Z", 9);
  const std::string cmd("\x01!ping\r\n");
  for (auto input : {cmd + frame, frame + cmd}) {
    for (size_t split = 0; split <= input.size(); ++split) {
      UsbMux<8> mux;
      std::vector<std::string> events;
      for (auto part : {input.substr(0, split), input.substr(split)}) {
        for (unsigned char c : part) {
          if (mux.feed(c, 42)) events.emplace_back(mux.line);
          if (mux.available()) {
            std::string bytes;
            while (mux.available()) bytes += char(mux.read());
            events.push_back(bytes);
          }
        }
      }
      assert(events.size() == 2);
      assert(events[input.front() == '<' ? 0 : 1] == frame);
      assert(events[input.front() == '<' ? 1 : 0] == "ping");
    }
  }
  UsbMux<8> mux;
  for (auto bad : {std::string(300, 'x') + "ping\n", std::string("pi\0ng\n", 6),
                   std::string("<\x09\0status\nxx", 12)}) {
    for (auto c : bad) assert(!mux.feed(c, 1) && !mux.available());
  }
  for (auto c : std::string("sta")) assert(!mux.feed(c, 2));
  for (auto c : std::string("ping")) assert(!mux.feed(c, 2000));
  assert(mux.feed('\n', 2000) && std::string(mux.line) == "ping");
  mux.feed('a', 2001);
  mux.reset();
  mux.feed('?', 2002);
  assert(mux.feed('\n', 2002) && std::string(mux.line) == "?");
}
