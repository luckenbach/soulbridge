// Bluetooth LE receipt printer (ESC/POS over service 18F0 / characteristic
// 2AF1, e.g. the Munbyn IMP001). Built only with -DSOULBRIDGE_PRINTER=1.
#pragma once
#if SOULBRIDGE_PRINTER
#include <ESPAsyncWebServer.h>

namespace printer {
// Start the BLE stack and the print task. Call before the ESP-NOW radio starts:
// with Bluetooth on, Wi-Fi has to run with modem sleep.
void begin();
// GET /print (page), GET /print/status, POST /print/image, /print/text, /print/forget.
void addRoutes(AsyncWebServer& server);
}  // namespace printer
#endif
