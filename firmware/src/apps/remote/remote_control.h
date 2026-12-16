#pragma once
// R/C (v0.70): drives the ACEBOTT car (github.com/JayPloss/acebott-car) over ESP-NOW. The packets are
// car_protocol.h, a verbatim copy of the car firmware's; change both together.
//
// Opened, the app sends a PING every 250 ms on the channel the device is on (the car walks channels 1-13
// until a remote is heard, so it comes to this one). Cars answer with a HELLO. One car is picked by
// itself a second after it answered; with more, the person picks. Then a DRIVE every 50 ms carries the
// keys held at that moment, zeros when none are, and the car stops by itself 300 ms after the last one,
// so leaving the app stops it. Plain C++, no Arduino: the host test (firmware/tools/remote-test.cpp)
// runs it as the device does. The radio task only queues packets; everything here runs on the loop.
#include <stdint.h>
#include <string.h>

#include "car_protocol.h"

namespace remote {

constexpr uint32_t kPingMs = 250;
constexpr uint32_t kDriveMs = 50;
constexpr uint32_t kChooseMs = 1000;   // after the first answer, how long other cars get to answer too
constexpr uint32_t kCarLostMs = 3000;  // an owned car says HELLO every second; three missed is gone
constexpr uint16_t kHornMs = 250;
constexpr int kMaxCars = 4;
constexpr int kSpeedSteps = 5;         // 1..5, 20 % of full power each
constexpr int kStartSpeed = 3;

struct Car {
  uint8_t mac[6];
  char name[17];
  uint8_t ownerMac[6];
  uint8_t channel;
  uint8_t obstacleCm;  // 255: nothing in range
  uint32_t seenAt;
};

// The keys held right now.
struct Held {
  bool forward = false, back = false, spinLeft = false, spinRight = false, slideLeft = false, slideRight = false;
};

enum class View : uint8_t { Searching, Choosing, Driving, Lost, Busy };

inline bool zeroMac(const uint8_t mac[6]) { static const uint8_t zero[6] = {}; return memcmp(mac, zero, 6) == 0; }

class Controller {
 public:
  void open(uint32_t now, const uint8_t self[6]) {
    memcpy(self_, self, 6);
    count_ = 0; chosen_ = -1; firstAnswerAt_ = 0; selection_ = 0;
    lastPingAt_ = now - kPingMs; lastDriveAt_ = now - kDriveMs;
    sent_ = CarMsgDrive{}; seq_ = 0;
  }

  // A packet from the radio, already copied off the radio task. True if it was the car protocol's.
  bool onPacket(const uint8_t mac[6], const uint8_t *data, int length, uint32_t now) {
    if (length < static_cast<int>(sizeof(CarMsgHeader))) return false;
    CarMsgHeader header; memcpy(&header, data, sizeof(header));
    if (header.magic != CAR_PROTO_MAGIC) return false;
    if (header.version != CAR_PROTO_VERSION || header.type != CAR_MSG_HELLO || length < static_cast<int>(sizeof(CarMsgHello))) return true;
    CarMsgHello hello; memcpy(&hello, data, sizeof(hello));
    int at = find(mac);
    if (at < 0) {
      if (count_ == kMaxCars) return true;
      at = count_++;
      memcpy(cars_[at].mac, mac, 6);
    }
    Car &car = cars_[at];
    memcpy(car.name, hello.carName, 16); car.name[16] = 0;
    memcpy(car.ownerMac, hello.ownerMac, 6);
    car.channel = hello.channel; car.obstacleCm = hello.obstacleCm; car.seenAt = now;
    if (!firstAnswerAt_) firstAnswerAt_ = now ? now : 1;
    return true;
  }

  // Each loop: the packet to send now, if any, into out. Returns its length, 0 for nothing.
  size_t service(uint32_t now, const Held &held, uint8_t *out, size_t room) {
    if (chosen_ < 0) {
      forgetStale(now);
      if (firstAnswerAt_ && now - firstAnswerAt_ >= kChooseMs && count_ == 1) choose(0);
    }
    if (chosen_ < 0 || (lost(now) && now - lastPingAt_ >= kPingMs && now - lastDriveAt_ < kDriveMs)) {
      if (now - lastPingAt_ < kPingMs) return 0;
      lastPingAt_ = now;
      return ping(out, room);
    }
    if (now - lastDriveAt_ < kDriveMs) return 0;
    lastDriveAt_ = now;
    sent_.forward = axis(held.forward, held.back);
    sent_.turn = axis(held.spinRight, held.spinLeft);
    sent_.right = axis(held.slideRight, held.slideLeft);
    sent_.speed = static_cast<uint8_t>(speed_ * 100 / kSpeedSteps);
    return drive(out, room, sent_.forward, sent_.right, sent_.turn, sent_.speed);
  }

  // A DRIVE of zeros, sent once on leaving so the car stops at once rather than after its 300 ms.
  size_t stop(uint8_t *out, size_t room) { return chosen_ < 0 ? 0 : drive(out, room, 0, 0, 0, 0); }

  size_t horn(uint8_t *out, size_t room) {
    if (chosen_ < 0 || room < sizeof(CarMsgHorn)) return 0;
    CarMsgHorn message{};
    message.h = header(CAR_MSG_HORN); memcpy(message.carMac, cars_[chosen_].mac, 6); message.ms = kHornMs;
    memcpy(out, &message, sizeof(message)); return sizeof(message);
  }

  // Up and Down move through the cars while choosing; Enter takes one.
  void moveSelection(int step) { if (count_) selection_ = (selection_ + count_ + step) % count_; }
  void takeSelection() { if (selection_ < count_) choose(selection_); }
  void setSpeed(int step) { if (step >= 1 && step <= kSpeedSteps) speed_ = step; }

  View view(uint32_t now) const {
    if (chosen_ < 0) return count_ > 1 && firstAnswerAt_ && now - firstAnswerAt_ >= kChooseMs ? View::Choosing : View::Searching;
    if (lost(now)) return View::Lost;
    const Car &car = cars_[chosen_];
    if (!zeroMac(car.ownerMac) && memcmp(car.ownerMac, self_, 6) != 0) return View::Busy;
    return View::Driving;
  }
  bool connected(uint32_t now) const { return chosen_ >= 0 && !lost(now); }
  const Car *car() const { return chosen_ < 0 ? nullptr : &cars_[chosen_]; }
  int carCount() const { return count_; }
  const Car &carAt(int index) const { return cars_[index]; }
  int selection() const { return selection_; }
  int speed() const { return speed_; }
  const CarMsgDrive &lastDrive() const { return sent_; }

 private:
  static int8_t axis(bool plus, bool minus) { return static_cast<int8_t>(plus == minus ? 0 : plus ? 100 : -100); }
  bool lost(uint32_t now) const { return chosen_ >= 0 && now - cars_[chosen_].seenAt >= kCarLostMs; }
  int find(const uint8_t mac[6]) const {
    for (int index = 0; index < count_; index++) if (memcmp(cars_[index].mac, mac, 6) == 0) return index;
    return -1;
  }
  void forgetStale(uint32_t now) {
    for (int index = 0; index < count_;) {
      if (now - cars_[index].seenAt < kCarLostMs) { index++; continue; }
      cars_[index] = cars_[--count_];
    }
    if (!count_) firstAnswerAt_ = 0;
    if (selection_ >= count_) selection_ = count_ ? count_ - 1 : 0;
  }
  void choose(int index) {
    if (index != 0) { const Car picked = cars_[index]; cars_[index] = cars_[0]; cars_[0] = picked; }
    count_ = 1; chosen_ = 0; lastDriveAt_ -= kDriveMs;
  }
  CarMsgHeader header(uint8_t type) { CarMsgHeader h{}; h.magic = CAR_PROTO_MAGIC; h.version = CAR_PROTO_VERSION; h.type = type; h.seq = ++seq_; return h; }
  size_t ping(uint8_t *out, size_t room) {
    if (room < sizeof(CarMsgPing)) return 0;
    CarMsgPing message{}; message.h = header(CAR_MSG_PING); strncpy(message.remoteName, "KIDPUTER", sizeof(message.remoteName));
    memcpy(out, &message, sizeof(message)); return sizeof(message);
  }
  size_t drive(uint8_t *out, size_t room, int8_t forward, int8_t right, int8_t turn, uint8_t speed) {
    if (room < sizeof(CarMsgDrive)) return 0;
    CarMsgDrive message{};
    message.h = header(CAR_MSG_DRIVE); memcpy(message.carMac, cars_[chosen_].mac, 6);
    message.forward = forward; message.right = right; message.turn = turn; message.speed = speed;
    memcpy(out, &message, sizeof(message)); return sizeof(message);
  }

  uint8_t self_[6] = {};
  Car cars_[kMaxCars] = {};
  int count_ = 0;
  int chosen_ = -1;
  int selection_ = 0;
  int speed_ = kStartSpeed;
  uint32_t firstAnswerAt_ = 0;
  uint32_t lastPingAt_ = 0;
  uint32_t lastDriveAt_ = 0;
  uint16_t seq_ = 0;
  CarMsgDrive sent_{};
};

}  // namespace remote
