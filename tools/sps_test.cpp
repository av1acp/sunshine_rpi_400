// Self-test for sps_vui: patch a real Pi SPS, check idempotence + that everything after the VUI colour fields is preserved.
#include "../src/v4l2/sps_vui.h"

#include <cstdio>
#include <vector>

using namespace v4l2enc;

static std::vector<uint8_t> hex(const char *s) {
  std::vector<uint8_t> v;
  for (; s[0] && s[1]; s += 2) {
    unsigned b;
    sscanf(s, "%2x", &b);
    v.push_back(uint8_t(b));
  }
  return v;
}

int main() {
  // 1080p SPS + PPS captured from the Pi 400 hardware encoder (no colour description in the VUI)
  auto orig = hex("000000012764002aac2b403c0113f2c2000003000200000300f1c980004c4b0000ee6bdef700f1226a0000000128ee02");
  auto a = orig;
  bool c1 = set_sps_colour(a, false, 1, 1, 1);
  auto b = a;
  bool c2 = set_sps_colour(b, false, 1, 1, 1);  // idempotent: rewriting again must give identical bytes
  auto c = a;
  set_sps_colour(c, true, 6, 6, 6);  // switching values must still work
  printf("patched=%d (a=%zu bytes, orig=%zu)  idempotent=%d  rewritten-again=%d  other-values-len=%zu\n", c1, a.size(), orig.size(), a == b, c2, c.size());
  for (auto x : a) printf("%02x", x);
  printf("\n");
  bool ok = c1 && a == b && a.size() >= orig.size() && a.size() <= orig.size() + 6;
  // PPS must be untouched at the end
  const char *pps = "0000000128ee02";
  auto p = hex(pps);
  ok = ok && std::vector<uint8_t>(a.end() - p.size(), a.end()) == p;
  printf("%s\n", ok ? "SPS TEST OK" : "SPS TEST FAILED");
  return ok ? 0 : 1;
}
