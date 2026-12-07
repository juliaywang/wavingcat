// Original LilyGO T-Display. Select Setup25 in TFT_eSPI.
#include <WiFi.h>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>
#include <ESP32Servo.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <time.h>
#include <esp_random.h>

const char* WIFI_NAME = "Barnard Guest";
const int SERVO_PIN = 25;
const unsigned long PHOTO_INTERVAL = 15000;
const unsigned long RETRY_INTERVAL = 10000;
const int NEXT_CAT_BUTTON = 35;  // Right button with screen facing you, USB at bottom.

portMUX_TYPE buttonLock = portMUX_INITIALIZER_UNLOCKED;
volatile bool buttonPending;
volatile uint32_t lastPressMicros;

void IRAM_ATTR requestCat() {
  uint32_t now = micros();
  portENTER_CRITICAL_ISR(&buttonLock);
  if (now - lastPressMicros >= 150000) {
    buttonPending = true;
    lastPressMicros = now;
  }
  portEXIT_CRITICAL_ISR(&buttonLock);
}

TFT_eSPI screen;
Servo paw;
uint8_t photo[32 * 1024];
size_t photoLength;
bool tooLarge;
unsigned long lastAttempt;
unsigned long waitTime;

void statusMessage(const char* message) {
  Serial.println(message);
  screen.fillScreen(TFT_BLACK);
  screen.setCursor(0, 8);
  screen.setTextColor(TFT_CYAN, TFT_BLACK);
  screen.println("Cat Companion");
  screen.setTextColor(TFT_WHITE, TFT_BLACK);
  screen.println();
  screen.println(message);
}

// The JPEG decoder supplies a small rectangle of RGB565 pixels at a time.
bool drawBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* pixels) {
  screen.pushImage(x, y, w, h, pixels);
  return true;
}

esp_err_t receivePhoto(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_DATA || tooLarge) {
    return ESP_OK;
  }
  size_t count = event->data_len;
  if (count > sizeof(photo) - photoLength) {
    tooLarge = true;
    return ESP_OK;
  }
  memcpy(photo + photoLength, event->data, count);
  photoLength += count;
  return ESP_OK;
}

bool loadPhoto() {
  // Vary the URL so an HTTP cache does not keep serving the same random cat.
  String url = "https://cataas.com/cat?width=240&height=135&fit=cover&t=";
  url += String(esp_random());

  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.timeout_ms = 12000;
  config.event_handler = receivePhoto;
  auto client = esp_http_client_init(&config);
  if (!client) {
    return false;
  }

  photoLength = 0;
  tooLarge = false;
  esp_http_client_set_header(client, "Accept", "image/jpeg");
  esp_err_t result = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  Serial.printf("CATAAS HTTP %d, %u bytes, %s\n", status,
                (unsigned)photoLength, esp_err_to_name(result));
  if (result != ESP_OK || status != 200 || tooLarge || photoLength < 2) {
    return false;
  }

  uint16_t width = 0, height = 0;
  if (TJpgDec.getJpgSize(&width, &height, photo, photoLength) != JDR_OK ||
      !width || !height || width > screen.width() || height > screen.height()) {
    return false;
  }

  screen.fillScreen(TFT_BLACK);
  return TJpgDec.drawJpg((screen.width() - width) / 2, (screen.height() - height) / 2,
                         photo, photoLength) == JDR_OK;
}

void setup() {
  Serial.begin(115200);
  screen.init();
  pinMode(4, OUTPUT);
  digitalWrite(4, HIGH);
  screen.setRotation(1);
  screen.setTextSize(2);
  screen.setSwapBytes(true);
  statusMessage("Joining Wi-Fi...");

  pinMode(NEXT_CAT_BUTTON, INPUT);  // T-Display has an onboard pull-up.
  attachInterrupt(digitalPinToInterrupt(NEXT_CAT_BUTTON), requestCat, FALLING);
  TJpgDec.setCallback(drawBlock);

  paw.setPeriodHertz(50);
  paw.attach(SERVO_PIN, 1000, 2000);
  paw.write(85);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_NAME);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
}

void loop() {
  portENTER_CRITICAL(&buttonLock);
  bool pressed = buttonPending;
  buttonPending = false;
  portEXIT_CRITICAL(&buttonLock);

  if (!pressed && millis() - lastAttempt < waitTime) {
    delay(20);
    return;
  }

  lastAttempt = millis();
  waitTime = RETRY_INTERVAL;
  if (WiFi.status() != WL_CONNECTED) {
    statusMessage("Waiting for Wi-Fi");
    return;
  }
  if (time(nullptr) < 1700000000) {
    statusMessage("Syncing clock...");
    return;
  }
  if (!loadPhoto()) {
    statusMessage("Photo unavailable.\nRetrying...");
    return;
  }

  lastAttempt = millis();  // Give each displayed photo a full 15 seconds.
  for (int i = 0; i < 2; i++) {
    paw.write(120);
    delay(350);
    paw.write(85);
    delay(350);
  }
  waitTime = PHOTO_INTERVAL;
}
