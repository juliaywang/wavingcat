const char* WIFI_SSID = "Barnard Guest";
const char* WIFI_PASSWORD = "";
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>
#include <ESP32Servo.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <esp_heap_caps.h>

constexpr uint8_t BUTTON_PINS[] = {35, 0}; // Both built-in active-low buttons
constexpr int SERVO_PIN = 25;  // Wire servo signal here
constexpr int REST_ANGLE = 90;
constexpr int WAVE_ANGLE = 125; // Start small; adjust to your printed paw
constexpr uint32_t PHOTO_INTERVAL = 15000;
constexpr uint32_t RETRY_INTERVAL = 5000;
constexpr int PHOTO_W = 240, PHOTO_H = 135; // Use the entire display
constexpr size_t MAX_JPEG = 48 * 1024;

TFT_eSPI tft;
bool renderJpeg = false; // Validate JPEG before drawing its small blocks
Servo paw;
QueueHandle_t requests, results, buttonEvents;
uint8_t jpeg[MAX_JPEG];
// Ownership: worker writes jpeg, sends result, then waits for next request.
// Main loop decodes jpeg before it can send another request.
bool busy = false, waving = false;
uint32_t pendingPresses = 0; // Keep distinct presses while a photo downloads
int readyLength = 0; // Holds one prefetched JPEG until it is displayed
uint32_t retryAt = 0;
uint32_t nextPhoto = 0, waveStepAt = 0;
int waveStep = 0;
const int waveAngles[] = {WAVE_ANGLE, REST_ANGLE, WAVE_ANGLE, REST_ANGLE,
                          WAVE_ANGLE, REST_ANGLE};

// Bounded HTTP sink. HTTPClient handles chunked transfer encoding for us.
class JpegSink : public Stream {
public:
  size_t used = 0;
  uint32_t began = millis();
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* p, size_t n) override {
    if (n > MAX_JPEG - used || millis() - began > 20000) return 0;
    memcpy(jpeg + used, p, n);
    used += n;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};

void status(const char* message) {
  Serial.println(message); // Diagnostics only; no text on the screen
}

bool jpegBlock(int16_t x, int16_t y, uint16_t w, uint16_t h,
               uint16_t* pixels) {
  if (renderJpeg) tft.pushImage(x, y, w, h, pixels);
  return true;
}

// Runs on a worker task so HTTP and WiFi waits do not block the button/servo.
void photoWorker(void*) {
  uint8_t request;
  for (;;) {
    xQueueReceive(requests, &request, portMAX_DELAY);
    int length = -1;
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      uint32_t started = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - started < 15000)
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("WiFi: connected; signal %d dBm\n", WiFi.RSSI());
      IPAddress serverIP;
      int dnsOK = WiFi.hostByName("cataas.com", serverIP);
      Serial.printf("DNS: %s\n", dnsOK == 1 ? "OK" : "FAILED");
      Serial.printf("Memory before HTTPS: free %u; largest block %u bytes\n",
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      if (dnsOK != 1) {
        xQueueSend(results, &length, portMAX_DELAY);
        continue;
      }
      // Scope releases TLS buffers BEFORE the main loop decodes the JPEG.
      WiFiClientSecure client;
      // Classroom prototype: encrypted connection but no server authentication.
      // For deployment, replace with setCACert() and a maintained CA certificate.
      client.setInsecure();
      client.setHandshakeTimeout(10);
      HTTPClient http;
      http.setConnectTimeout(8000);
      http.setTimeout(8000);
      http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
      String url = "https://cataas.com/cat?width=240&height=135&fit=cover&format=jpeg";
      url += "&_=" + String(esp_random()); // Avoid cached responses
      if (http.begin(client, url)) {
        http.addHeader("Accept", "image/jpeg");
        http.addHeader("Cache-Control", "no-cache");
        int code = http.GET();
        Serial.printf("HTTP: %d; content length: %d\n", code, http.getSize());
        if (code < 0) {
          char tlsMessage[160] = {};
          int tlsCode = client.lastError(tlsMessage, sizeof(tlsMessage));
          Serial.printf("HTTP error: %s\n", HTTPClient::errorToString(code).c_str());
          Serial.printf("TLS error: %d; %s\n", tlsCode, tlsMessage);
        }
        if (code == HTTP_CODE_OK && http.getSize() <= (int)MAX_JPEG) {
          JpegSink sink;
          int received = http.writeToStream(&sink);
          if (received > 2 && (size_t)received == sink.used &&
              jpeg[0] == 0xFF && jpeg[1] == 0xD8) length = received;
        }
        http.end();
      }
    } else {
      Serial.printf("WiFi connection failed; status %d\n", (int)WiFi.status());
    }
    xQueueSend(results, &length, portMAX_DELAY);
  }
}

bool displayPhoto(int length) {
  uint16_t width = 0, height = 0;
  if (TJpgDec.getJpgSize(&width, &height, jpeg, length) != JDR_OK ||
      width == 0 || height == 0) return false;
  // Also tolerate a server returning a larger image, up to decoder scale 1/8.
  uint8_t scale = 1;
  while (scale < 8 && ((width + scale - 1) / scale > PHOTO_W ||
                      (height + scale - 1) / scale > PHOTO_H)) scale *= 2;
  int w = (width + scale - 1) / scale, h = (height + scale - 1) / scale;
  if (w > PHOTO_W || h > PHOTO_H) return false;
  TJpgDec.setJpgScale(scale);
  int x = (PHOTO_W - w) / 2, y = (PHOTO_H - h) / 2;
  // First validate the entire image without touching the current display.
  // Both passes use the decoder's small workspace, not a full-screen buffer.
  renderJpeg = false;
  JRESULT result = TJpgDec.drawJpg(x, y, jpeg, length);
  if (result != JDR_OK) {
    Serial.printf("JPEG validation failed: %d\n", (int)result);
    return false;
  }
  if (w != PHOTO_W || h != PHOTO_H) tft.fillScreen(TFT_BLACK);
  renderJpeg = true;
  result = TJpgDec.drawJpg(x, y, jpeg, length);
  renderJpeg = false;
  Serial.printf("JPEG decode: %d; %ux%u\n", (int)result, width, height);
  return result == JDR_OK;
}

void startWave() {
  Serial.printf("Servo wave: GPIO %d, %d to %d degrees\n",
                SERVO_PIN, REST_ANGLE, WAVE_ANGLE);
  waving = true;
  waveStep = 0;
  paw.write(waveAngles[0]);
  waveStepAt = millis();
}

void updateWave() {
  if (!waving || millis() - waveStepAt < 250) return;
  waveStepAt = millis();
  ++waveStep;
  if (waveStep >= (int)(sizeof(waveAngles) / sizeof(waveAngles[0]))) {
    waving = false;
    paw.write(REST_ANGLE);
  } else paw.write(waveAngles[waveStep]);
}

// Independent state for each button; a hold produces one press until released.
struct ButtonState {
  int lastReading = HIGH;
  int stable = HIGH;
  uint32_t changedAt = 0;
};
bool debouncePress(ButtonState& button, int reading, uint32_t now);
bool debouncePress(ButtonState& button, int reading, uint32_t now) {
  if (reading != button.lastReading) {
    button.changedAt = now;
    button.lastReading = reading;
  }
  if ((uint32_t)(now - button.changedAt) >= 20 && reading != button.stable) {
    button.stable = reading;
    return reading == LOW;
  }
  return false;
}

void buttonWorker(void*) {
  ButtonState buttons[2];
  for (;;) {
    uint32_t now = millis();
    for (int i = 0; i < 2; ++i) {
      if (debouncePress(buttons[i], digitalRead(BUTTON_PINS[i]), now)) {
        uint8_t pin = BUTTON_PINS[i];
        if (xQueueSend(buttonEvents, &pin, 0) != pdTRUE)
          Serial.println("Button event queue full; press again");
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void collectButtonPresses() {
  uint8_t pin;
  while (xQueueReceive(buttonEvents, &pin, 0) == pdTRUE) {
    ++pendingPresses;
    Serial.printf("Button GPIO %u registered; pending photos: %lu\n",
                  pin, (unsigned long)pendingPresses);
  }
}

void fatal(const char* message) {
  status(message);
  for (;;) delay(1000);
}

void setup() {
  Serial.begin(115200);
  Serial.println("CatCompanion: both buttons v4; servo GPIO 25");
  pinMode(35, INPUT); // GPIO35 uses the board's external pull-up
  pinMode(0, INPUT_PULLUP);
  tft.init();
  tft.setRotation(1);
  pinMode(4, OUTPUT);
  digitalWrite(4, HIGH);
  tft.fillScreen(TFT_BLACK);
  if (tft.width() != 240 || tft.height() != 135)
    fatal("Select TFT setup 25!");
  TJpgDec.setCallback(jpegBlock);
  TJpgDec.setSwapBytes(false);
  tft.setSwapBytes(true); // Decoder outputs native RGB565; swap once for the LCD
  paw.setPeriodHertz(50);
  paw.attach(SERVO_PIN, 1000, 2000);
  if (!paw.attached()) fatal("Servo attach failed");
  paw.write(REST_ANGLE);
  // Test the same wave before WiFi starts, to isolate wiring/power from networking.
  Serial.println("Startup servo test: three waves before WiFi");
  delay(350);
  startWave();
  while (waving) {
    updateWave();
    delay(1);
  }
  Serial.println("Startup servo commands complete (motion is not sensed)");
  requests = xQueueCreate(1, sizeof(uint8_t));
  results = xQueueCreate(1, sizeof(int));
  buttonEvents = xQueueCreate(16, sizeof(uint8_t));
  if (!requests || !results || !buttonEvents) fatal("Queue allocation failed");
  // A higher-priority, sleeping task keeps detecting taps during JPEG drawing.
  if (xTaskCreate(buttonWorker, "catButtons", 3072, nullptr, 2, nullptr) != pdPASS)
    fatal("Button task allocation failed");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // Reduce network latency while USB-powered
  if (xTaskCreate(photoWorker, "catDownload", 8192, nullptr, 1, nullptr) != pdPASS)
    fatal("Worker allocation failed");
  nextPhoto = millis(); // Fetch the first photo immediately
}

void loop() {
  collectButtonPresses();
  updateWave();
  int length;
  if (busy && xQueueReceive(results, &length, 0) == pdTRUE) {
    busy = false;
    if (length > 0) {
      readyLength = length;
      status("Next cat ready");
    } else {
      retryAt = millis() + RETRY_INTERVAL;
      status("Download failed; retry in 5s");
    }
  }

  // The worker stays idle while a ready JPEG is being held or decoded.
  // A press can display it immediately, even during the previous paw wave.
  if (readyLength > 0 &&
      (pendingPresses > 0 || (int32_t)(millis() - nextPhoto) >= 0)) {
    bool shown = displayPhoto(readyLength);
    readyLength = 0;
    if (shown) {
      if (pendingPresses > 0) --pendingPresses;
      startWave();
      nextPhoto = millis() + PHOTO_INTERVAL;
      retryAt = millis();
      status("Cat displayed; prefetching next photo");
    } else {
      retryAt = millis() + RETRY_INTERVAL;
      status("JPEG decode failed; retry in 5s");
    }
  }

  // Fetch the next cat ahead of time, while the current one stays on screen.
  // One buffer bounds RAM use; queued presses consume subsequent photos in order.
  if (!busy && readyLength == 0 && (int32_t)(millis() - retryAt) >= 0) {
    uint8_t request = 1;
    if (xQueueSend(requests, &request, 0) == pdTRUE) {
      busy = true;
      status("Downloading next cat...");
    }
  }
  delay(1);
}
