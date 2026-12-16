// Host test of the R/C app's controller (firmware/src/apps/remote/remote_control.h).
//   g++ -std=c++11 -I firmware/src firmware/tools/remote-test.cpp -o /tmp/remote-test && /tmp/remote-test
#include <cassert>
#include <cstdio>
#include <cstring>
#include "apps/remote/remote_control.h"

using namespace remote;

static const uint8_t kSelf[6] = {0x02, 0, 0, 0, 0, 0x01};
static const uint8_t kCarA[6] = {0x02, 0, 0, 0, 0, 0xA1};
static const uint8_t kCarB[6] = {0x02, 0, 0, 0, 0, 0xB2};
static const uint8_t kOther[6] = {0x02, 0, 0, 0, 0, 0x99};

static void hello(Controller &c, const uint8_t mac[6], const char *name, uint32_t now, const uint8_t *owner = nullptr, uint8_t cm = 255) {
  CarMsgHello m{}; m.h.magic = CAR_PROTO_MAGIC; m.h.version = CAR_PROTO_VERSION; m.h.type = CAR_MSG_HELLO;
  strncpy(m.carName, name, sizeof(m.carName)); if (owner) memcpy(m.ownerMac, owner, 6); m.channel = 6; m.obstacleCm = cm;
  assert(c.onPacket(mac, reinterpret_cast<uint8_t *>(&m), sizeof(m), now));
}

static uint8_t typeOf(const uint8_t *out) { CarMsgHeader h; memcpy(&h, out, sizeof(h)); return h.type; }

int main() {
  uint8_t out[64];
  Held none;
  Controller c; c.open(1000, kSelf);

  // Searching: a PING at once, then every 250 ms, nothing in between.
  assert(c.service(1000, none, out, sizeof out) == sizeof(CarMsgPing) && typeOf(out) == CAR_MSG_PING);
  assert(c.service(1100, none, out, sizeof out) == 0);
  assert(c.service(1250, none, out, sizeof out) == sizeof(CarMsgPing));
  assert(c.view(1250) == View::Searching && !c.car());

  // Not the car protocol: SupaChat's packets are left alone.
  const uint8_t chat[12] = {'S', 'U', 'P', 'A'};
  assert(!c.onPacket(kCarA, chat, sizeof chat, 1260));
  assert(!c.onPacket(kCarA, chat, 3, 1260));

  // One car answers; a second later it is picked by itself and DRIVEs start, zeros with no key held.
  hello(c, kCarA, "ACEBOTT-352C", 1300);
  c.service(1500, none, out, sizeof out);
  assert(!c.car());
  size_t n = c.service(2300, none, out, sizeof out);
  assert(c.car() && strcmp(c.car()->name, "ACEBOTT-352C") == 0);
  assert(n == sizeof(CarMsgDrive) && typeOf(out) == CAR_MSG_DRIVE);
  CarMsgDrive d; memcpy(&d, out, sizeof d);
  assert(memcmp(d.carMac, kCarA, 6) == 0 && d.forward == 0 && d.right == 0 && d.turn == 0 && d.speed == 60);
  assert(c.view(2300) == View::Driving);

  // Held keys: forward and spin right, speed 5. Every 50 ms, never faster.
  Held go; go.forward = true; go.spinRight = true;
  c.setSpeed(5);
  assert(c.service(2320, go, out, sizeof out) == 0);
  assert(c.service(2350, go, out, sizeof out) == sizeof(CarMsgDrive));
  memcpy(&d, out, sizeof d);
  assert(d.forward == 100 && d.turn == 100 && d.right == 0 && d.speed == 100);
  // Opposite keys cancel; slide left alone.
  Held slide; slide.slideLeft = true; slide.forward = true; slide.back = true;
  c.service(2400, slide, out, sizeof out); memcpy(&d, out, sizeof d);
  assert(d.forward == 0 && d.right == -100 && d.turn == 0);
  // Released: zeros on the very next tick.
  c.service(2450, none, out, sizeof out); memcpy(&d, out, sizeof d);
  assert(d.forward == 0 && d.right == 0 && d.turn == 0);
  c.setSpeed(9); assert(c.speed() == 5); c.setSpeed(1); assert(c.speed() == 1);

  // The horn and the stop on leaving name the car.
  assert(c.horn(out, sizeof out) == sizeof(CarMsgHorn) && typeOf(out) == CAR_MSG_HORN);
  CarMsgHorn horn; memcpy(&horn, out, sizeof horn); assert(memcmp(horn.carMac, kCarA, 6) == 0 && horn.ms == kHornMs);
  assert(c.stop(out, sizeof out) == sizeof(CarMsgDrive));

  // Another remote owns it: Busy. Ours: Driving.
  hello(c, kCarA, "ACEBOTT-352C", 2500, kOther);
  assert(c.view(2500) == View::Busy);
  hello(c, kCarA, "ACEBOTT-352C", 2600, kSelf, 23);
  assert(c.view(2600) == View::Driving && c.car()->obstacleCm == 23);

  // Three seconds without a HELLO: lost. DRIVEs go on, with PINGs between them, until it answers.
  assert(c.view(5600) == View::Lost && !c.connected(5600));
  int pings = 0, drives = 0;
  for (uint32_t t = 5600; t < 6600; t += 2) {
    if (!c.service(t, none, out, sizeof out)) continue;
    if (typeOf(out) == CAR_MSG_PING) pings++; else drives++;
  }
  assert(pings >= 3 && pings <= 5 && drives >= 19 && drives <= 21);
  hello(c, kCarA, "ACEBOTT-352C", 6600, kSelf);
  assert(c.view(6600) == View::Driving);

  // Two cars: nobody picks; the person chooses with Down and Enter.
  Controller two; two.open(0, kSelf);
  hello(two, kCarA, "ACEBOTT-352C", 100);
  hello(two, kCarB, "ACEBOTT-77F0", 150);
  two.service(1200, none, out, sizeof out);
  assert(two.view(1200) == View::Choosing && !two.car() && two.carCount() == 2);
  two.moveSelection(1); two.takeSelection();
  assert(two.car() && memcmp(two.car()->mac, kCarB, 6) == 0);
  assert(two.service(1201, none, out, sizeof out) == sizeof(CarMsgDrive));
  memcpy(&d, out, sizeof d); assert(memcmp(d.carMac, kCarB, 6) == 0);

  // A car that stops answering before it is picked is forgotten; a wrong version is the protocol's but ignored.
  Controller gone; gone.open(0, kSelf);
  hello(gone, kCarA, "ACEBOTT-352C", 100);
  hello(gone, kCarB, "ACEBOTT-77F0", 150);
  hello(gone, kCarB, "ACEBOTT-77F0", 3200);
  gone.service(3300, none, out, sizeof out);
  assert(gone.carCount() == 1);
  gone.service(4200, none, out, sizeof out);
  assert(gone.car() && memcmp(gone.car()->mac, kCarB, 6) == 0);
  CarMsgHello old{}; old.h.magic = CAR_PROTO_MAGIC; old.h.version = CAR_PROTO_VERSION + 1; old.h.type = CAR_MSG_HELLO;
  Controller fresh; fresh.open(0, kSelf);
  assert(fresh.onPacket(kCarA, reinterpret_cast<uint8_t *>(&old), sizeof old, 10) && fresh.carCount() == 0);

  // Leaving before any car: nothing to stop.
  assert(fresh.stop(out, sizeof out) == 0 && fresh.horn(out, sizeof out) == 0);

  printf("remote-test: all passed\n");
  return 0;
}
