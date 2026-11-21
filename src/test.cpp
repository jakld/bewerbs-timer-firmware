#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>

const char* ssid = "ESP32_Latency_Test";
const char* password = "123";

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
    if (type == WS_EVT_DATA) {
        data[len] = '\0';

        // Immediately echo the exact same data packet back to the specific sender
        client->text((char*)data);
    }
}

void setup() {
    Serial.begin(9600);

    // Maximize Wi-Fi transmission power for testing at 70 meters
    WiFi.mode(WIFI_AP);
    WiFi.softAP(ssid, password, 6, 0, 4);
    delay(100);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);
    server.begin();

    Serial.println("ESP32 Echo Server Started. Connect your phone!");
}

void loop() {
    ws.cleanupClients();
}