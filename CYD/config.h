// Roost - compile-time configuration that is NOT user specific.
// (Location, MQTT server, WiFi etc. live in settings.h / mywifi.h.)
#pragma once

// Set to 1 to get verbose serial logging (every MQTT message, touch coordinates...).
#define DEBUG_LOG 0
#define LOGF(...) do { if (DEBUG_LOG) Serial.printf(__VA_ARGS__); } while (0)

// Show the (currently hidden) energy bar. It shares screen space with the Tado grid.
#define SHOW_ENERGY_BAR 0

#define MIDEA_POWER_SCALE 1.2f // fudge factor to convert Midea current/voltage to actual power (watts)

/////////////////////////////////////
// Screen geometry
/////////////////////////////////////
#define SCREEN_W        320
#define SCREEN_H        240
#define GRAPH_HEIGHT    230          // height of the history graphs
#define HISTORY_LEN     SCREEN_W     // one sample per horizontal pixel

// Sprite positions / sizes
#define POWER_X   0
#define POWER_Y   0
#define POWER_W   160
#define POWER_H   160
#define TANK_X    250
#define TANK_Y    4
#define TANK_W    60
#define TANK_LABEL_H 30                    // space above the four temperature layers for the ASHP hot water target
#define TANK_LAYER_H 41                    // height of each of the four layers
#define TANK_H    (TANK_LABEL_H + 4 * TANK_LAYER_H)   // the layers therefore start 30 px lower than before (y = 34)
// Hot water "time to go": minutes until the top of the tank reaches (heat pump target - TANK_ETA_MARGIN_C), drawn in the
// middle of the tank. The top probe is sampled into a short window; a straight line through it gives the heating rate.
#define TANK_ETA_MARGIN_C        3.0f           // the heat pump stops about this far below its target
#define TANK_ETA_SAMPLE_MS       (30*1000)      // one top-probe sample every 30 s ...
#define TANK_ETA_WINDOW_SAMPLES  24             // ... 24 of them = the last 12 minutes
#define TANK_ETA_MIN_SAMPLES     12             // no estimate until 6 minutes of samples have been collected
#define TANK_ETA_MIN_RISE_C      0.5f           // the top must have risen this much over the window, else "--" (not heating yet)
#define TANK_ETA_MAX_MIN         120            // longer than this is drawn as ">2h"
#define ASHP_X    178
#define ASHP_Y    5       // sits 15 px higher than before to make room for the energy line (ends where the battery starts)
#define ASHP_W    70
#define ASHP_H    78
#define ASHP_ENERGY_MAX_GAP_MS (300*1000) // stop counting energy if midea/current has not been received for this long
#define ASHP_ENERGY_SAVE_MS    ((60*60) * 1000 )  // (60sec * 60 min* 1000ms =1 hour)  save the day's energy total to flash at most this often
#define SOLAR_ENERGY_MAX_GAP_MS (120*1000) // stop counting solar energy if no solaredge message has arrived for this long (it publishes every 10 s)
#define SOLAR_ENERGY_SAVE_MS   ASHP_ENERGY_SAVE_MS   // save the day's solar total to flash at most this often
#define GRID_ENERGY_MAX_GAP_MS (120*1000) // stop counting grid energy if no mains power message has arrived for this long
#define GRID_ENERGY_SAVE_MS    ASHP_ENERGY_SAVE_MS   // save the day's grid total to flash at most this often
#define ENERGY_X  0
#define ENERGY_Y  200
#define ENERGY_W  160
#define ENERGY_H  30
#define TADO_X    3
#define TADO_Y    170
#define TADO_W    160
#define TADO_H    70
// "No data" warning: a red "?" is drawn on a widget when its source has been silent this long.
// (Check how often each publisher really sends with  mosquitto_sub -v  and adjust.)
#define STALE_GRID_MS       (120*1000)     // the active grid source (ANKER_METER_PREFIX total_power, else TASMOTA_POWER_TOPIC)
#define GRID_METER_TIMEOUT_MS (120*1000)   // Anker meter silent this long: fall back to the Tasmota monitor
#define STALE_SOLAR_MS      (300*1000)     // solaredge
#define STALE_BATTERY_MS    (300*1000)     // anker/battery/curr/battery_power
#define STALE_ASHP_MS       (300*1000)     // midea/current
#define STALE_IMMERSION_MS  (600*1000)     // roost/immersion_power
#define STALE_TANK_MS       (600*1000)     // roost/hot_water_tank_top
#define STALE_TADO_MS      (3600*1000)     // tado/<device>/current_temperature, per room
#define STALE_CHECK_MS        (1*1000)     // how often the ages are checked

// Tado temperature history (graph opened by touching the Tado grid)
#define TADO_HIST_SAMPLES      144       // samples kept per room
#define TADO_HIST_INTERVAL_MS  (300*1000) // one sample every 5 minutes: 144 x 5 min = 12 hours
#define OUTSIDE_HIST_SAMPLES      96         // outside temperature history: 1 byte per sample, 96 bytes in all
#define OUTSIDE_HIST_INTERVAL_MS  (900*1000) // one sample every 15 minutes: 96 x 15 min = 24 hours
#define OUTSIDE_GRAPH_STEP_C      5          // the graph's auto range is widened to multiples of this (and grid lines are drawn at it)
#define TADO_GRAPH_STEP_C      5         // the graph scale runs between multiples of this (auto range)
#define TADO_GRAPH_MIN_C       10        // scale used until there is any data
#define TADO_GRAPH_MAX_C       30
#define BATTERY_X    178
#define BATTERY_Y    83
#define BATTERY_W    70
#define BATTERY_H    80
#define ARROW_ANIM_MS          100      // house overview arrow animation frame period
#define ARROW_ANIM_STEP_PX     3        // how far the dashes move each frame (pixels)
#define ARROW_ANIM_MIN_W       100.0f   // arrows carrying less than this are drawn static (as with the arrowhead)
#define FAN_ANIM_MS            100      // heat pump fan animation frame period
#define FAN_RPM_MIN            50       // midea/fan_speed below this: the fan is drawn stopped
#define FAN_RPM_MEDIUM         300      // from this speed (rpm) the fan turns at the medium rate
#define FAN_RPM_FAST           600      // from this speed (rpm) the fan turns at the fast rate
#define FAN_STEP_SLOW_DEG      12       // rotation per frame at each rate, degrees (the blades repeat every 90)
#define FAN_STEP_MEDIUM_DEG    25
#define FAN_STEP_FAST_DEG      40

// Web mirror (webmirror.h): read-only web page that shows what is on the TFT
#define WEB_MIRROR_ENABLED         1     // 0 removes the web server completely
#define WEB_MIRROR_STRIP_ROWS      8     // screen rows read back per step (RAM use: about 1.6 KB per row)
#define WEB_MIRROR_MIN_INTERVAL_MS 500   // refuse screenshots requested more often than this
#define IMMERSION_W  70  
#define IMMERSION_X  178  
#define IMMERSION_Y  161
#define IMMERSION_W  70  
#define IMMERSION_H  53
#define OUTSIDE_X    250     // outside temperature (thermometer icon + value), below the hot water tank
#define OUTSIDE_Y    200
#define OUTSIDE_W    70
#define OUTSIDE_H    40
#define IMMERSION_MAX_POWER_W 1200.0f   // immersion element rating: the heater icon turns red at this power


/////////////////////////////////////
// Touch screen
/////////////////////////////////////
#define XPT2046_IRQ  36
#define XPT2046_MOSI 32
#define XPT2046_MISO 39
#define XPT2046_CLK  25
#define XPT2046_CS   33

// Raw touch -> screen calibration
#define TOUCH_X_MIN 290
#define TOUCH_X_MAX 3670
#define TOUCH_Y_MIN 390
#define TOUCH_Y_MAX 3740

/////////////////////////////////////
// Backlight (LEDC PWM)
/////////////////////////////////////
#define LCD_BACK_LIGHT_PIN 21
#define LEDC_CHANNEL_0     0
#define LEDC_TIMER_12_BIT  12
#define LEDC_BASE_FREQ     5000

#define BACKLIGHT_FULL     255
#define BACKLIGHT_DIM      32

/////////////////////////////////////
// Timing (milliseconds)
/////////////////////////////////////
#define REDRAW_MIN_INTERVAL_MS  (10*1000) // at most one dashboard redraw per this period
#define TOUCH_HOLD_MS           (20*1000) // keep a touched screen up this long
#define TOUCH_RELEASE_MS          100   // debounce: finger must be up this long
#define CHICKEN_FLASH_PERIOD_MS  (2*1000) // backlight toggle period at chicken bedtime
#define ASHP_VIEW_TIMEOUT_MS    (20*1000) // heat pump graph / set-point view closes itself after this
#define WIFI_CONNECT_TIMEOUT_MS (30*1000)
#define MQTT_RETRY_MS            (5*1000)

/////////////////////////////////////
// Over-the-air updates (ArduinoOTA, LAN only)
/////////////////////////////////////
#define OTA_ENABLED   1                // 0 removes OTA completely
#ifndef DEVICE_NAME
#define DEVICE_NAME   roostcyd         // normally set per environment in platformio.ini
#endif
#define ROOST_STR2(x) #x
#define ROOST_STR(x)  ROOST_STR2(x)
#define OTA_HOSTNAME  ROOST_STR(DEVICE_NAME)
#define FW_BUILD      __DATE__ " " __TIME__

/////////////////////////////////////
// MQTT
/////////////////////////////////////
#define MQTT_PORT          1883
#define MQTT_BUFFER_SIZE   1024   // PubSubClient default (256) silently drops bigger messages
#define MQTT_SOCKET_TIMEOUT_S 5

/////////////////////////////////////
// Domain constants
/////////////////////////////////////
#define MIDEA_OFF_TARGET_TEMP 20.0f   // target temperature the heat pump reports when "off"
