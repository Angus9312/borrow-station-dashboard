#include <Arduino.h>
#include <atomic>
#include <errno.h>
#include "WiFi.h"
#include "VideoStream.h"
#include "VideoStreamOverlay.h"
#include "RTSP.h"
#include "StreamIO.h"
#include "NNObjectDetection.h"
#include "lwip/sockets.h"
#undef read
#if __has_include("StationConfig.h")
#include "StationConfig.h"
#else
#include "StationConfig.example.h"
#endif
#include "RfidReader.h"
#include "Dashboard.h"

// AmebaPro2 reports whether the video driver successfully opened any channel.
extern "C" int video_open_status(void);
extern "C" int rtw_get_random_bytes(void *destination, uint32_t length);

constexpr int kTrig = 2;
constexpr int kEcho = 1;
constexpr int kVideoChannel = 0;
constexpr int kDetectionChannel = 3;
constexpr int kPersonClass = 0;
constexpr int kBottleClass = 39;
constexpr uint32_t kSampleMs = 100;
constexpr uint32_t kRfidPollMs = 200;
constexpr uint32_t kBriefMissMs = 600;
constexpr uint32_t kMaxMissFrames = 4;
constexpr uint32_t kStartupMs = 8000;
constexpr uint32_t kLeaveMs = 800;
constexpr uint32_t kCameraRetryMs = 3000;
constexpr uint32_t kCameraTestMs = 15000;
constexpr size_t kEventCapacity = 12;

struct Card {
  char uid[30];
};
struct Event {
  uint32_t timeMs;
  uint32_t session;
  const char *action;
  char borrower;
};

class StationRtsp : public RTSP {
 public:
  bool configured() const { return _p_mmf_context != nullptr; }
};

Card cards[2] = {};
int learnSlot = -1;
char currentBorrower = '-';
Event events[kEventCapacity] = {};
size_t nextEvent = 0;
size_t eventCount = 0;
uint32_t sessionId = 0;
uint32_t bootToken[2] = {};
bool sessionHasPerson = false;
bool sessionRegistered = false;
bool sessionBorrowed = false;

// Match the resolution and frame rate of the working standalone camera probe.
VideoSetting mainVideo(VIDEO_VGA, 10, VIDEO_H264, 0);
VideoSetting detectionVideo(576, 320, 10, VIDEO_RGB, 0);
NNObjectDetection detector;
StationRtsp rtsp;
StreamIO cameraToDetector(1, 1);
StreamIO cameraToRtsp(1, 1);
std::atomic<uint32_t> lastPersonAt{0};
std::atomic<uint32_t> lastBottleAt{0};
std::atomic<bool> personFound{false};
std::atomic<bool> frameReceived{false};
std::atomic<bool> rtspActive{false};
uint32_t missedFrames = 0;  // Inference callback only during a session.
uint32_t lastOverlayAt = 0;
bool overlayVisible = false;
bool cameraConfigured = false;
bool detectionLinked = false;
bool cameraOn = false;
bool previewOn = false;
bool cameraTestOn = false;
bool cameraStartFailed = false;
uint32_t lastCameraFailureAt = 0;
uint32_t farSince = 0;
bool trackingFar = false;
uint32_t cameraStartedAt = 0;
bool inferenceSeen = false;
bool inferenceTimedOut = false;
int rtspPort = 0;
int distanceCm = 0;
bool rfidReady = false;
int listener = -1;

void logEvent(const char *action, char borrower, uint32_t eventSession);
void logEvent(const char *action) { logEvent(action, '-', sessionId); }

void logEvent(const char *action, char borrower, uint32_t eventSession) {
  events[nextEvent] = {millis(), eventSession, action, borrower};
  nextEvent = (nextEvent + 1) % kEventCapacity;
  if (eventCount < kEventCapacity) ++eventCount;
  Serial.print("[EVENT] ");
  Serial.print(action);
  Serial.print(" borrower=");
  Serial.print(borrower);
  Serial.print(" holder=");
  Serial.print(currentBorrower);
  Serial.print(" session=");
  Serial.println(eventSession);
}

void onDetection(std::vector<ObjectDetectionResult> results) {
  bool foundPerson = false;
  bool foundBottle = false;
  for (auto &result : results) {
    foundPerson |= result.type() == kPersonClass;
    foundBottle |= result.type() == kBottleClass;
  }
  const uint32_t now = millis();
  if (foundPerson) {
    lastPersonAt.store(now);
    personFound.store(true);
  }
  if (foundBottle) lastBottleAt.store(now);

  const bool hasOverlay = foundPerson || foundBottle;
  if (hasOverlay) {
    lastOverlayAt = now;
    missedFrames = 0;
  } else if (missedFrames <= kMaxMissFrames) {
    ++missedFrames;
  }

  if (rtspActive.load() && (hasOverlay || (overlayVisible &&
      (missedFrames > kMaxMissFrames || now - lastOverlayAt >= kBriefMissMs)))) {
    OSD.createBitmap(kVideoChannel);
    for (auto &result : results) {
      const bool isPerson = result.type() == kPersonClass;
      if (!isPerson && result.type() != kBottleClass) continue;
      const int left = constrain(int(result.xMin() * mainVideo.width()), 0, mainVideo.width() - 1);
      const int right = constrain(int(result.xMax() * mainVideo.width()), 0, mainVideo.width() - 1);
      const int top = constrain(int(result.yMin() * mainVideo.height()), 0, mainVideo.height() - 1);
      const int bottom = constrain(int(result.yMax() * mainVideo.height()), 0, mainVideo.height() - 1);
      if (right > left && bottom > top) {
        const uint32_t color = isPerson ? OSD_COLOR_GREEN : OSD_COLOR_YELLOW;
        OSD.drawRect(kVideoChannel, left, top, right, bottom, 3, color);
        char label[16];
        snprintf(label, sizeof(label), "%s %d%%", isPerson ? "Person" : "Bottle", result.score());
        const int textWidth = OSD.getTextWidth(kVideoChannel) * strlen(label);
        const int textHeight = OSD.getTextHeight(kVideoChannel);
        const int maxLabelX = (std::max)(0, mainVideo.width() - textWidth);
        const int maxLabelY = (std::max)(0, mainVideo.height() - textHeight);
        const int labelX = constrain(left, 0, maxLabelX);
        const int labelY = constrain(top - textHeight, 0, maxLabelY);
        OSD.drawText(kVideoChannel, labelX, labelY, label, color);
      }
    }
    OSD.update(kVideoChannel);
    overlayVisible = hasOverlay;
  }
  frameReceived.store(true);
}

void stopVideoStream() {
  if (rtspActive.exchange(false)) {
    cameraToRtsp.end();
    OSD.end();
    rtsp.end();
    if (video_open_status()) Camera.channelEnd(kVideoChannel);
  }
  rtspPort = 0;
}

bool startCamera() {
  if (!cameraConfigured) {
    mainVideo.setBitrate(800 * 1024);
    Camera.configVideoChannel(kVideoChannel, mainVideo);
    Camera.configVideoChannel(kDetectionChannel, detectionVideo);
    cameraConfigured = true;
  }
  Serial.println("[CAMERA] Starting VGA 640x480 at 10 fps");
  Camera.videoInit();

  // Open the encoded video channel first so the RTSP listener is tested
  // independently of the YOLO model and its RGB channel.
  if (WiFi.status() == WL_CONNECTED) {
    rtsp.configVideo(mainVideo);
    if (rtsp.configured()) rtsp.begin();
    const int port = rtsp.configured() ? rtsp.getPort() : 0;
    if (port > 0 && port <= 65535) {
      cameraToRtsp.registerInput(Camera.getStream(kVideoChannel));
      cameraToRtsp.registerOutput(rtsp);
      if (cameraToRtsp.begin() == 0) {
        Camera.channelBegin(kVideoChannel);
        if (!video_open_status()) {
          Serial.println("[CAMERA] H.264 channel did not open. Check the camera model and ribbon.");
          cameraToRtsp.end();
          rtsp.end();
          Camera.videoDeinit();
          return false;
        }
        OSD.configVideo(kVideoChannel, mainVideo);
        OSD.begin();
        rtspActive.store(true);
        rtspPort = port;
        Serial.println("[CAMERA] H.264 video channel opened.");
        Serial.print("[RTSP] rtsp://");
        Serial.print(WiFi.localIP());
        Serial.print(':');
        Serial.print(rtspPort);
        Serial.println('/');
      } else {
        rtsp.end();
        Serial.println("[RTSP] Video link could not start.");
      }
    } else {
      if (rtsp.configured()) rtsp.end();
      Serial.println("[RTSP] Could not obtain the server port.");
    }
  } else {
    Serial.println("[RTSP] Wi-Fi disconnected. Connect both devices to the same network.");
  }

  lastPersonAt.store(0);
  lastBottleAt.store(0);
  personFound.store(false);
  frameReceived.store(false);
  missedFrames = 0;
  lastOverlayAt = 0;
  overlayVisible = false;
  inferenceSeen = false;
  inferenceTimedOut = false;
  sessionHasPerson = false;
  sessionRegistered = false;
  if (rtspPort > 0) delay(350);
  Serial.println("[YOLO] Starting YOLOv7-Tiny RGB channel.");
  detector.configVideo(detectionVideo);
  detector.modelSelect(OBJECT_DETECTION, DEFAULT_YOLOV7TINY, NA_MODEL, NA_MODEL);
  detector.setResultCallback(onDetection);
  detector.begin();
  cameraToDetector.registerInput(Camera.getStream(kDetectionChannel));
  cameraToDetector.setStackSize();
  cameraToDetector.setTaskPriority();
  cameraToDetector.registerOutput(detector);
  detectionLinked = cameraToDetector.begin() == 0;
  if (detectionLinked) {
    Camera.channelBegin(kDetectionChannel);
  } else {
    Serial.println("[YOLO] RGB stream link did not start.");
    detector.end();
  }
  if (!video_open_status()) {
    Serial.println("[CAMERA] No video channel opened. Check the camera model and ribbon.");
    if (detectionLinked) {
      cameraToDetector.end();
      detector.end();
      detectionLinked = false;
    }
    stopVideoStream();
    Camera.videoDeinit();
    return false;
  }
  cameraStartedAt = millis();
  cameraOn = true;
  return true;
}

void stopCamera() {
  if (detectionLinked) {
    cameraToDetector.end();
    Camera.channelEnd(kDetectionChannel);
    detector.end();
    detectionLinked = false;
  }
  stopVideoStream();
  Camera.videoDeinit();
  cameraOn = false;
  previewOn = false;
  cameraTestOn = false;
}

void beginSession() {
  ++sessionId;
  sessionBorrowed = false;
  cameraStartFailed = !startCamera();
  if (cameraStartFailed) {
    lastCameraFailureAt = millis();
    logEvent("camera_error");
    Serial.println("[CAMERA] Start failed. Automatic mode retries after 3 seconds while distance is within range.");
  } else {
    logEvent("camera_start");
  }
}

void sampleDistance() {
  digitalWrite(kTrig, HIGH);
  delayMicroseconds(10);
  digitalWrite(kTrig, LOW);
  const uint32_t echoUs = pulseIn(kEcho, HIGH, 25000);
  const int measured = (echoUs * 343UL + 10000) / 20000;
  distanceCm = measured >= 2 && measured <= 400 ? measured : 0;
  const uint32_t now = millis();
  const bool near = distanceCm > 0 && distanceCm <= kNearCm;
  if (near) {
    trackingFar = false;
    if (!cameraOn && (!cameraStartFailed || now - lastCameraFailureAt >= kCameraRetryMs)) {
      Serial.print("[CAMERA] Start requested at ");
      Serial.print(distanceCm);
      Serial.println(" cm");
      beginSession();
    }
    return;
  }
  if (!trackingFar) {
    trackingFar = true;
    farSince = now;
  }
  if (now - farSince >= kLeaveMs) cameraStartFailed = false;
}

bool personVisible() {
  if (!cameraOn || !personFound.load()) return false;
  const uint32_t lastSeen = lastPersonAt.load();
  return millis() - lastSeen < kBriefMissMs;
}

void updateSession() {
  if (!cameraOn) return;
  const uint32_t now = millis();
  if (!inferenceSeen && frameReceived.load()) {
    inferenceSeen = true;
    logEvent("camera_ready");
  }
  if (!sessionHasPerson && personFound.load()) {
    sessionHasPerson = true;
    logEvent("person_detected");
  }
  if (!inferenceSeen && !inferenceTimedOut && now - cameraStartedAt >= kStartupMs) {
    inferenceTimedOut = true;
    logEvent("inference_timeout");
    Serial.println("[CAMERA] No frames. Verify Tools > Camera Options and the camera ribbon.");
  }
  if (previewOn) return;
  if (cameraTestOn && now - cameraStartedAt >= kCameraTestMs) cameraTestOn = false;
  if (!cameraTestOn && trackingFar && now - farSince >= kLeaveMs) {
    if (sessionHasPerson && !sessionRegistered) logEvent("visit_without_swipe");
    if (distanceCm == 0) {
      Serial.println("[CAMERA] Stop: no valid ultrasonic echo for 0.8 seconds.");
    } else {
      Serial.print("[CAMERA] Stop: out of range, last distance ");
      Serial.print(distanceCm);
      Serial.println(" cm");
    }
    logEvent("camera_stop");
    stopCamera();
  }
}

void readSerialCommand() {
  static char command[20] = {};
  static size_t size = 0;
  while (Serial.available()) {
    const char character = Serial.read();
    if (character == '\r' || character == '\n') {
      if (size == 0) continue;
      command[size] = '\0';
      if ((strcmp(command, "learn a") == 0 || strcmp(command, "learn b") == 0) &&
          currentBorrower == '-') {
        learnSlot = command[6] - 'a';
        Serial.println("[RFID] Tap the test tag to enroll");
      } else if (strcmp(command, "cancel") == 0) {
        learnSlot = -1;
      } else if (strcmp(command, "camera test") == 0) {
        if (!cameraOn) {
          Serial.println("[CAMERA] Manual test: bypassing the distance trigger for 15 seconds.");
          beginSession();
          cameraTestOn = cameraOn;
        } else {
          Serial.println("[CAMERA] A session is already active.");
        }
      } else if (strcmp(command, "stream on") == 0) {
        if (WiFi.status() != WL_CONNECTED) {
          Serial.println("[RTSP] Connect the board to Wi-Fi first.");
        } else if (cameraOn) {
          Serial.println("[RTSP] Wait for the current camera session to finish.");
        } else {
          beginSession();
          previewOn = cameraOn && rtspPort > 0;
        }
      } else if (strcmp(command, "stream off") == 0) {
        if (previewOn) {
          logEvent("camera_stop");
          stopCamera();
        }
      } else {
        Serial.println("[STATION] Commands: learn a / learn b / cancel / camera test / stream on / stream off");
      }
      size = 0;
    } else if (size < sizeof(command) - 1) {
      command[size++] = character;
    }
  }
}

void pollCard() {
  static uint32_t lastPoll = 0;
  static uint32_t lastProbe = 0;
  const uint32_t now = millis();
  if (now - lastPoll < kRfidPollMs) return;
  lastPoll = now;
  const uint8_t version = Rfid::readRegister(Rfid::kVersionReg);
  if (version == 0 || version == 0xFF) {
    if (rfidReady || now - lastProbe >= 2000) {
      Serial.println("[RFID] FAIL: Check module power and SPI wiring");
      lastProbe = now;
    }
    rfidReady = false;
    return;
  }
  if (!rfidReady) {
    if (now - lastProbe < 2000) return;
    lastProbe = now;
    if (!Rfid::ready()) return;
    Rfid::configureReader();
    rfidReady = true;
    Serial.println("[RFID] READY");
  }
  if (!Rfid::requestTag()) return;
  uint8_t uid[10];
  const size_t length = Rfid::selectTag(uid);
  if (!length) {
    Serial.println("[RFID] Read failed. Present one tag.");
    Rfid::restartField();
    return;
  }

  char uidText[30];
  for (size_t i = 0; i < length; ++i) {
    snprintf(uidText + i * 3, sizeof(uidText) - i * 3,
             i + 1 == length ? "%02X" : "%02X:", static_cast<unsigned>(uid[i]));
  }
  Serial.print("[RFID] UID=");
  Serial.println(uidText);
  Rfid::haltTag();

  int slot = -1;
  for (int i = 0; i < 2; ++i) {
    if (strcmp(cards[i].uid, uidText) == 0) slot = i;
  }
  if (learnSlot >= 0) {
    if (slot >= 0 && slot != learnSlot) {
      Serial.println("[RFID] Already enrolled to the other borrower. Tap a different tag.");
      return;
    }
    strcpy(cards[learnSlot].uid, uidText);
    logEvent("enrolled", 'A' + learnSlot, 0);
    learnSlot = -1;
    return;
  }
  if (slot < 0) {
    logEvent("unknown_tag", '-', cameraOn ? sessionId : 0);
    return;
  }
  const char borrower = 'A' + slot;
  if (currentBorrower != '-' && currentBorrower != borrower) {
    logEvent("held_by_other", borrower, cameraOn ? sessionId : 0);
    return;
  }
  const bool returning = currentBorrower == borrower;
  currentBorrower = returning ? '-' : borrower;
  if (cameraOn) {
    sessionRegistered = true;
    sessionBorrowed |= !returning;
  }
  logEvent(returning ? "return" : "borrow", borrower, cameraOn ? sessionId : 0);
}

bool sendBytes(int client, const char *data, size_t length)
{
    const uint32_t started = millis();
    while (length > 0 && millis() - started < 220) {
        const int sent = lwip_send(client, data, length, MSG_DONTWAIT);
        if (sent > 0) {
            data += sent;
            length -= sent;
        } else if (sent < 0 && errno == EWOULDBLOCK) {
            delay(1);
        } else {
            break;
        }
    }
    return length == 0;
}

void sendResponse(int client, const char *status, const char *type, const char *body)
{
    char header[160];
    const size_t length = strlen(body);
    snprintf(header, sizeof(header),
             "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
             "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
             status, type, (unsigned)length);
    if (sendBytes(client, header, strlen(header))) {
        sendBytes(client, body, length);
    }
}

const char *cameraState() {
  if (!cameraOn) return cameraStartFailed ? "start_failed" : "off";
  if (inferenceSeen) return "on";
  return inferenceTimedOut ? "no_inference" : "starting";
}

void escapeAssetName(char *output) {
  for (const unsigned char *character = reinterpret_cast<const unsigned char *>(kAssetName);
       *character; ++character) {
    if (*character < 0x20 || *character == '"' || *character == '\\') {
      snprintf(output, 7, "\\u%04x", static_cast<unsigned>(*character));
      output += 6;
    } else {
      *output++ = *character;
    }
  }
  *output = '\0';
}

void sendStatus(int client) {
  char distance[12] = "null";
  if (distanceCm > 0) snprintf(distance, sizeof(distance), "%d", distanceCm);
  char asset[sizeof(kAssetName) * 6];
  escapeAssetName(asset);
  const uint32_t now = millis();
  const uint32_t lastBottle = lastBottleAt.load();
  const bool bottle = cameraOn && lastBottle != 0 && now - lastBottle < kBriefMissMs;
  char body[1600 + sizeof(asset)];
  const int prefixSize = snprintf(body, sizeof(body),
      "{\"distanceCm\":%s,\"nearCm\":%d,\"camera\":\"%s\",\"person\":%s,\"rfid\":%s,"
      "\"bottle\":%s,\"borrowed\":%s,\"asset\":\"",
      distance, kNearCm, cameraState(), personVisible() ? "true" : "false", rfidReady ? "true" : "false",
      bottle ? "true" : "false", sessionBorrowed ? "true" : "false");
  if (prefixSize < 0 || static_cast<size_t>(prefixSize) >= sizeof(body)) return;

  // Copy the name by bytes so the formatter cannot miscount its UTF-8 characters.
  const size_t assetBytes = strlen(asset);
  size_t used = static_cast<size_t>(prefixSize);
  if (sizeof(body) - used <= assetBytes + 4) return;
  memcpy(body + used, asset, assetBytes);
  used += assetBytes;
  body[used++] = '"';
  body[used++] = ',';

  const size_t remaining = sizeof(body) - used;
  const int cameraSize = snprintf(body + used, remaining,
      "\"bootId\":\"%08lx%08lx\",\"uptimeMs\":%lu,"
      "\"record\":%s,\"port\":%d,\"preview\":%s,\"session\":%lu,\"holder\":\"%c\",\"events\":[",
      static_cast<unsigned long>(bootToken[0]),
      static_cast<unsigned long>(bootToken[1]), static_cast<unsigned long>(now),
      cameraOn && !previewOn && sessionHasPerson && rtspPort > 0 ? "true" : "false",
      rtspPort, previewOn ? "true" : "false", static_cast<unsigned long>(sessionId), currentBorrower);
  if (cameraSize < 0 || static_cast<size_t>(cameraSize) >= remaining - 2) return;
  used += cameraSize;

  for (size_t i = 0; i < eventCount; ++i) {
    const Event &event = events[(nextEvent + kEventCapacity - 1 - i) % kEventCapacity];
    const size_t eventSpace = sizeof(body) - used;
    const int added = snprintf(body + used, eventSpace,
        "%s{\"ms\":%lu,\"session\":%lu,\"action\":\"%s\",\"borrower\":\"%c\"}",
        i ? "," : "", static_cast<unsigned long>(event.timeMs),
        static_cast<unsigned long>(event.session), event.action, event.borrower);
    if (added < 0 || static_cast<size_t>(added) >= eventSpace - 2) break;
    used += added;
  }
  strcpy(body + used, "]}");
  sendResponse(client, "200 OK", "application/json", body);
}

void serveDashboard()
{
    if (listener < 0) {
        return;
    }
    const int client = lwip_accept(listener, nullptr, nullptr);
    if (client < 0) {
        return;
    }

    char request[96] = {};
    size_t requestLength = 0;
    size_t headerBytes = 0;
    bool requestLineComplete = false;
    bool headerLineEmpty = true;
    bool headersComplete = false;
    const uint32_t started = millis();

    while (millis() - started < 220 && headerBytes < 4096) {
        char byte;
        const int received = lwip_recv(client, &byte, sizeof(byte), MSG_DONTWAIT);
        if (received < 0 && errno == EWOULDBLOCK) {
            delay(1);
            continue;
        }
        if (received <= 0) {
            break;
        }
        ++headerBytes;
        if (byte == '\r') {
            continue;
        }
        if (!requestLineComplete) {
            if (byte == '\n') {
                requestLineComplete = true;
            } else if (requestLength == sizeof(request) - 1) {
                break;
            } else {
                request[requestLength++] = byte;
            }
        } else if (byte == '\n') {
            if (headerLineEmpty) {
                headersComplete = true;
                break;
            }
            headerLineEmpty = true;
        } else {
            headerLineEmpty = false;
        }
    }

    if (headersComplete) {
        if (strncmp(request, "GET / HTTP/1.", 13) == 0) {
            sendResponse(client, "200 OK", "text/html; charset=utf-8", DASHBOARD);
        } else if (strncmp(request, "GET /status HTTP/1.", 19) == 0) {
            sendStatus(client);
        } else {
            sendResponse(client, "404 Not Found", "text/plain", "");
        }
    }
    lwip_close(client);
}

int startDashboard()
{
    const int listener = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0) {
        return -1;
    }

    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (lwip_bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 ||
        lwip_listen(listener, 2) < 0 ||
        lwip_fcntl(listener, F_SETFL, O_NONBLOCK) < 0) {
        lwip_close(listener);
        return -1;
    }
    return listener;
}

void setup() {
  Serial.begin(115200);
  rtw_get_random_bytes(bootToken, sizeof(bootToken));
  pinMode(kTrig, OUTPUT);
  digitalWrite(kTrig, LOW);
  pinMode(kEcho, INPUT);
  Rfid::begin();
  Serial.print("[STATION] Asset: ");
  Serial.println(kAssetName);
  Serial.print("[STATION] Camera trigger distance (cm): ");
  Serial.println(kNearCm);
  Serial.println("[CAMERA] Distance hold mode; start failures retry while object is in range.");
  Serial.println("[RFID] Enroll tags with learn a or learn b and a newline.");
  Serial.println("[CAMERA] Send camera test with a newline to test one session.");
  Serial.println("[RTSP] Send stream on / stream off for live preview.");

  if (*wifiName && WiFi.begin(wifiName, wifiPassword) == WL_CONNECTED) {
    listener = startDashboard();
    Serial.print(listener >= 0 ? "[WEB] http://" : "[WEB] Listener failed, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("[WEB] Wi-Fi unavailable. USB monitoring is active.");
  }
}

void loop() {
  static uint32_t lastSample = 0;
  static uint32_t lastReport = 0;
  const uint32_t now = millis();
  if (now - lastSample >= kSampleMs) {
    lastSample = now;
    sampleDistance();
  }
  updateSession();
  readSerialCommand();
  pollCard();
  serveDashboard();

  if (millis() - lastReport >= 1000) {
    lastReport = millis();
    Serial.print("[STATUS] ms=");
    Serial.print(lastReport);
    Serial.print(" distance=");
    if (distanceCm > 0) {
      Serial.print(distanceCm);
      Serial.print("cm");
    } else {
      Serial.print("no_echo");
    }
    Serial.print(" camera=");
    Serial.print(cameraState());
    Serial.print(" person=");
    Serial.print(personVisible() ? "yes" : "no");
    Serial.print(" session=");
    Serial.print(sessionId);
    Serial.print(" holder=");
    Serial.println(currentBorrower);
  }
  delay(5);
}
