#pragma once
#include <Arduino.h>

namespace Rfid {

// AMB82 Mini to RC522, using GPIO for a slow SPI mode 0 test.
// RC522 power: 3.3V to VDD33, GND to GND. Leave IRQ open.
constexpr uint8_t kResetPin = 6;
constexpr uint8_t kSelectPin = 12;  // SDA/SS on the RC522
constexpr uint8_t kMosiPin = 13;
constexpr uint8_t kMisoPin = 14;
constexpr uint8_t kClockPin = 15;
constexpr unsigned int kHalfClockUs = 5;
constexpr uint8_t kCommandReg = 0x01;
constexpr uint8_t kInterruptReg = 0x04;
constexpr uint8_t kErrorReg = 0x06;
constexpr uint8_t kFifoDataReg = 0x09;
constexpr uint8_t kFifoLevelReg = 0x0A;
constexpr uint8_t kControlReg = 0x0C;
constexpr uint8_t kBitFramingReg = 0x0D;
constexpr uint8_t kTxModeReg = 0x12;
constexpr uint8_t kRxModeReg = 0x13;
constexpr uint8_t kTxControlReg = 0x14;
constexpr uint8_t kTxAskReg = 0x15;
constexpr uint8_t kTimerModeReg = 0x2A;
constexpr uint8_t kTimerPrescalerReg = 0x2B;
constexpr uint8_t kTimerReloadHighReg = 0x2C;
constexpr uint8_t kTimerReloadLowReg = 0x2D;
constexpr uint8_t kVersionReg = 0x37;

uint8_t transferByte(uint8_t outgoing) {
  uint8_t incoming = 0;
  for (uint8_t mask = 0x80; mask != 0; mask >>= 1) {
    digitalWrite(kMosiPin, (outgoing & mask) ? HIGH : LOW);
    delayMicroseconds(kHalfClockUs);
    digitalWrite(kClockPin, HIGH);
    delayMicroseconds(kHalfClockUs);
    if (digitalRead(kMisoPin) == HIGH) {
      incoming |= mask;
    }
    digitalWrite(kClockPin, LOW);
  }
  return incoming;
}

uint8_t transferRegister(uint8_t command, uint8_t data) {
  digitalWrite(kSelectPin, LOW);
  transferByte(command);
  const uint8_t response = transferByte(data);
  delayMicroseconds(kHalfClockUs);
  digitalWrite(kSelectPin, HIGH);
  delayMicroseconds(kHalfClockUs);
  return response;
}

uint8_t readRegister(uint8_t address) {
  return transferRegister((address << 1) | 0x80, 0);
}

void writeRegister(uint8_t address, uint8_t value) {
  transferRegister(address << 1, value);
}

bool checkRegisterReadWrite() {
  // This check runs before enabling RF polling. Restore the timer setting.
  const uint8_t original = readRegister(kTimerReloadLowReg);
  writeRegister(kTimerReloadLowReg, 0x55);
  const uint8_t first = readRegister(kTimerReloadLowReg);
  writeRegister(kTimerReloadLowReg, 0xAA);
  const uint8_t second = readRegister(kTimerReloadLowReg);
  writeRegister(kTimerReloadLowReg, original);
  const uint8_t restored = readRegister(kTimerReloadLowReg);
  return first == 0x55 && second == 0xAA && restored == original;
}

void configureReader() {
  // ISO 14443-A at 106 kbit/s, with CRC handled by the sketch.
  writeRegister(kTxModeReg, 0);
  writeRegister(kRxModeReg, 0);
  writeRegister(kTxAskReg, 0x40);
  // Start a 25 ms timer automatically after sending a frame.
  writeRegister(kTimerModeReg, 0x80);
  writeRegister(kTimerPrescalerReg, 0xA9);
  writeRegister(kTimerReloadHighReg, 0x03);
  writeRegister(kTimerReloadLowReg, 0xE8);
  writeRegister(kTxControlReg, readRegister(kTxControlReg) | 0x03);
  delay(10);
}

bool exchangeFrame(const uint8_t *tx, size_t txSize, uint8_t txLastBits,
                   uint8_t *rx, size_t expectedRxSize) {
  writeRegister(kCommandReg, 0x00);  // Idle
  writeRegister(kInterruptReg, 0x7F);
  writeRegister(kFifoLevelReg, 0x80);
  for (size_t i = 0; i < txSize; ++i) {
    writeRegister(kFifoDataReg, tx[i]);
  }
  writeRegister(kBitFramingReg, txLastBits);
  writeRegister(kCommandReg, 0x0C);  // Transceive
  writeRegister(kBitFramingReg, 0x80 | txLastBits);  // StartSend

  bool received = false;
  const unsigned long started = millis();
  while (millis() - started < 40) {
    const uint8_t interrupt = readRegister(kInterruptReg);
    if (interrupt & 0x20) {
      received = true;
      break;
    }
    if (interrupt & 0x03) break;  // Error or timer
    delay(1);
  }
  if (!received || (readRegister(kErrorReg) & 0x1F) ||
      readRegister(kFifoLevelReg) != expectedRxSize ||
      (readRegister(kControlReg) & 0x07)) {
    writeRegister(kCommandReg, 0x00);
    return false;
  }
  for (size_t i = 0; i < expectedRxSize; ++i) {
    rx[i] = readRegister(kFifoDataReg);
  }
  return true;
}

uint16_t crcA(const uint8_t *data, size_t size) {
  uint16_t crc = 0x6363;
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
    }
  }
  return crc;
}

void appendCrcA(uint8_t *frame, size_t payloadSize) {
  const uint16_t crc = crcA(frame, payloadSize);
  frame[payloadSize] = static_cast<uint8_t>(crc);
  frame[payloadSize + 1] = crc >> 8;
}

size_t selectTag(uint8_t *uid) {
  const uint8_t levels[] = {0x93, 0x95, 0x97};
  size_t uidSize = 0;
  // Test one tag at a time. A collision aborts the scan.
  for (uint8_t level : levels) {
    const uint8_t query[] = {level, 0x20};
    uint8_t block[5];
    if (!exchangeFrame(query, sizeof(query), 0, block, sizeof(block)) ||
        (block[0] ^ block[1] ^ block[2] ^ block[3]) != block[4]) {
      return 0;
    }

    uint8_t select[9] = {level, 0x70, block[0], block[1], block[2], block[3], block[4]};
    appendCrcA(select, 7);
    uint8_t sak[3];
    if (!exchangeFrame(select, sizeof(select), 0, sak, sizeof(sak)) ||
        crcA(sak, 1) != (sak[1] | (static_cast<uint16_t>(sak[2]) << 8))) {
      return 0;
    }

    const bool moreLevels = (sak[0] & 0x04) != 0;
    if (moreLevels && (block[0] != 0x88 || level == 0x97)) return 0;
    for (size_t i = moreLevels ? 1 : 0; i < 4; ++i) {
      uid[uidSize++] = block[i];
    }
    if (!moreLevels) return uidSize;
  }
  return 0;
}

void printHexByte(uint8_t value) {
  if (value < 0x10) Serial.print('0');
  Serial.print(value, HEX);
}

void begin() {
  pinMode(kSelectPin, OUTPUT);
  digitalWrite(kSelectPin, HIGH);
  pinMode(kClockPin, OUTPUT);
  digitalWrite(kClockPin, LOW);
  pinMode(kMosiPin, OUTPUT);
  digitalWrite(kMosiPin, LOW);
  pinMode(kMisoPin, INPUT_PULLUP);
  pinMode(kResetPin, OUTPUT);
  digitalWrite(kResetPin, LOW);
  delay(10);
  digitalWrite(kResetPin, HIGH);
  delay(50);
}

bool ready() {
  const uint8_t version = readRegister(kVersionReg);
  return version != 0 && version != 0xFF &&
         version == readRegister(kVersionReg) && checkRegisterReadWrite();
}

bool requestTag() {
  const uint8_t request = 0x26;
  uint8_t atqa[2];
  return exchangeFrame(&request, 1, 7, atqa, sizeof(atqa));
}

void haltTag() {
  uint8_t halt[4] = {0x50, 0x00};
  appendCrcA(halt, 2);
  exchangeFrame(halt, sizeof(halt), 0, nullptr, 0);
}

void restartField() {
  const uint8_t control = readRegister(kTxControlReg);
  writeRegister(kTxControlReg, control & 0xFC);
  delay(20);
  writeRegister(kTxControlReg, control | 0x03);
  delay(10);
}
}
