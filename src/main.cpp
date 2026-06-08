#include <Arduino.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>

#define BUTTON_PIN 27

const char* ssid = "BewerbsTimer";
const char* password = nullptr;

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");


bool lastButtonState = HIGH;   // raw previous reading
bool buttonState = HIGH;       // debounced stable state

unsigned long lastDebounceTime = 0;
unsigned long pressStartTime = 0;

bool pressedEventSent = false;
bool rstEventSent = false;

const unsigned long debounceDelay = 50; // 50ms debounce time
const unsigned long longButtonPressTime = 1500; // 1.5s to send long press to detect long press

void setup() {
  Serial.begin(115200);

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  WiFi.mode(WIFI_AP);
  WiFi.setTxPower(WIFI_POWER_19_5dBm); // max power

  // softAP(ssid, password, channel, hidden, max_connection)
  WiFi.softAP(ssid, password, 6, 0, 4);

  Serial.println("\n--- BewerbsTimer AP Started ---");
  Serial.print("SSID: "); Serial.println(ssid);
  Serial.print("IP Address: "); Serial.println(WiFi.softAPIP());

  // Attach WebSocket Handler
  server.addHandler(&ws);

  // Start web server
  server.begin();
  Serial.println("WebSocket server started on /ws");
}

void loop() {
  // Clean up disconnected clients to free up ESP32 memory
  ws.cleanupClients();

  bool reading = digitalRead(BUTTON_PIN);
  unsigned long now = millis();

  // Track any raw state change
  if (reading != lastButtonState) {
    lastDebounceTime = now;
  }

  // Once the input has stayed unchanged for debounceDelay,
  // treat it as the new stable button state
  if ((now - lastDebounceTime) > debounceDelay) {
    if (reading != buttonState) {
      buttonState = reading;

      if (buttonState == LOW) {
        // Button became stably pressed
        pressStartTime = now;
        pressedEventSent = false;
        rstEventSent = false;
      } else {
        // Button released, reset one-shot flags
        pressStartTime = 0;
        pressedEventSent = false;
        rstEventSent = false;
      }
    }
  }

  // While button is held, emit events only once
  if (buttonState == LOW) {
    unsigned long heldTime = now - pressStartTime;

    if (!pressedEventSent && heldTime >= debounceDelay) {
      Serial.println("Sending PRESSED");
      ws.textAll("PRESSED");
      pressedEventSent = true;
    }

    if (!rstEventSent && heldTime >= longButtonPressTime) {
      Serial.println("Sending RST");
      ws.textAll("RST");
      rstEventSent = true;
    }
  }

  lastButtonState = reading;
}