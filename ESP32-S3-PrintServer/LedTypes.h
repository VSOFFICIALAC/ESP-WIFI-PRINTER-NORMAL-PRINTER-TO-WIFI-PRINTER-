#pragma once

// Keep this enum in a header so Arduino can see it before generating
// prototypes for functions that use it.

enum LedState {
  LED_STATE_OFF,
  LED_STATE_WIFI_CONNECTING,  // Alternating green and red.
  LED_STATE_AP_CONFIG,        // Blinking blue.
  LED_STATE_WAITING_PRINTER,  // Solid red. Printer off or disconnected.
  LED_STATE_IDLE_READY,       // Solid green.
  LED_STATE_PRINTING,         // Blinking green.
  LED_STATE_RESET_HELD,       // Blinking red.
  LED_STATE_PRINTER_ERROR     // Blinking yellow. Error or unknown status.
};
