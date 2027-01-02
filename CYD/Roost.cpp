// Roost - home energy / heating dashboard for the ESP32 "Cheap Yellow Display" (CYD).
// Data arrives over MQTT; see the binding table in the MQTT section below.

#include <WiFi.h>
#include <time.h>
#include <ctype.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <TFT_eSPI.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <XPT2046_Touchscreen.h>  //https://github.com/PaulStoffregen/XPT2046_Touchscreen (Search for "XPT2046")
#include <sunset.h>

#include "settings.h"
#include "config.h"
#if OTA_ENABLED
#include "ota.h"      // before mywifi.h: its macros must not clash with library headers
#endif
#if __has_include("mywifi.h")
#include "mywifi.h"
#else
#error "mywifi.h is missing: copy mywifi.h.example to mywifi.h and fill in your WiFi details."
#endif
#include "util.h"
#if WEB_MIRROR_ENABLED
#include "webmirror.h"
#endif
#include "src/generated/icon_ashp.h"   
#include "src/generated/icon_grid.h"   
#include "src/generated/icon_heater.h" 
#include "src/generated/icon_plug.h"   
#include "src/generated/icon_sun.h"    
#include "src/generated/icon_battery.h"
#include "src/generated/icon_anker.h"
#include "src/generated/icon_house.h"
#include "src/generated/icon_thermometer.h"

// #include "src/generated/icon_" //


/////////////////////////////////////
// Globals
/////////////////////////////////////
static SunSet sun;
static WiFiClient espClient;
static PubSubClient client(espClient);

static SPIClass mySpi = SPIClass(VSPI);
static XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);

static TFT_eSPI tft = TFT_eSPI();
static TFT_eSprite sprite_power    = TFT_eSprite(&tft);
static TFT_eSprite sprite_ashp     = TFT_eSprite(&tft);
static TFT_eSprite sprite_tank     = TFT_eSprite(&tft);
static TFT_eSprite sprite_energy   = TFT_eSprite(&tft);
static TFT_eSprite sprite_tado     = TFT_eSprite(&tft);
static TFT_eSprite sprite_battery  = TFT_eSprite(&tft);
static TFT_eSprite sprite_immersion= TFT_eSprite(&tft);
static TFT_eSprite sprite_outside  = TFT_eSprite(&tft);

// Tado rooms: the device name used in the MQTT topic (tado/<device>/...) and the short label drawn
// on the grid. Order matters (it is the index into the tado_* arrays and the position on the grid).
// device may be NULL for a room that has no Tado device.
// *** EDIT THE DEVICE NAMES to match which radiator valve is in which room. ***
struct Room { const char* device; const char* label; };
#define ROOM_COUNT 9
static const Room ROOMS[ROOM_COUNT] = {
   {"tado_smart_radiator_thermostat_va0278288640", "VA"},
   {"tado_smart_radiator_thermostat_va0446060800", "M" },  
   {"tado_smart_radiator_thermostat_va0462838016", "S" },
   {"tado_smart_radiator_thermostat_va1066359040", "St"},  
   {"tado_smart_radiator_thermostat_va1804818688", "Ba"},
   {"tado_smart_radiator_thermostat_va3287698432", "D" }, 
   {"tado_smart_radiator_thermostat_va2962512128", "L" }, 
   {"tado_smart_radiator_thermostat_va2592889088", "H" },
   {"tado_smart_thermostat_su3519503104",          "K" }
};
#define KITCHEN_INDEX 8   // central room: no radiator valve

struct LatestData {
   int   plug_heater = 1;
   float power = 0;
   float hot_water_tank_top = 0;
   float hot_water_tank_upper = 0;
   float hot_water_tank_lower = 0;
   float hot_water_tank_bottom = 0;
   float hotwater_minutes = 0;
   float hotwater_kwh = 0;
   float immersion_on = 0;
   float immersion_power = 0;
   float ashp_power = 0;
   float ashp_energy_today = 0;
   float tado_current_temperature[ROOM_COUNT] = {0};
   float tado_valve[ROOM_COUNT] = {0};   // radiator heating level as a percentage: tado heating_level 0..3 -> 0, 33, 67, 100
   float midea_current = 0;
   float midea_voltage = 0;
   float midea_power_mode = 0;
   float midea_fan_speed = 0;
   float midea_target_temperature = 0;
   float outside_temp = NAN;          // midea/t4, the heat pump's outside air sensor; NAN until the first message
   bool  midea_timer_mode = false;   // hot water timer mode (midea/mode = "timer"); false = manual
   float solaredge_power = 0;
   float anker_power = 0;
   float anker_energy = 0;
};
static LatestData latest_data;

// Data sources that can go quiet. One topic per source is its "heartbeat": when it has not been
// heard for the source's timeout the widget shows a red "?". SRC_NONE rows do not count.
enum Source { SRC_NONE = -1, SRC_GRID, SRC_SOLAR, SRC_BATTERY, SRC_ASHP, SRC_IMMERSION, SRC_TANK, SRC_COUNT };
struct SourceInfo { const char* name; uint32_t timeout_ms; };
static const SourceInfo SOURCES[SRC_COUNT] = {
   {"grid",      STALE_GRID_MS},      {"solar",  STALE_SOLAR_MS}, {"battery", STALE_BATTERY_MS},
   {"heat pump", STALE_ASHP_MS},      {"immersion", STALE_IMMERSION_MS}, {"hot water tank", STALE_TANK_MS},
};
static uint32_t source_last_ms[SRC_COUNT];      // millis() of the last message
static bool     source_seen[SRC_COUNT];         // at least one message since boot
static bool     source_stale[SRC_COUNT];        // silent for longer than the timeout
static uint32_t tado_last_ms[ROOM_COUNT];       // same, per Tado room (temperature topic)
static bool     tado_stale[ROOM_COUNT];

// Red "?" drawn last on a widget sprite; the black box behind it keeps it readable.
static void drawStaleMark(TFT_eSprite& spr, int x, int y) {
   spr.setTextColor(TFT_RED, TFT_BLACK);
   spr.drawString("?", x, y, 4);
   spr.setTextColor(TFT_WHITE, TFT_BLACK);       // sprites' default, which later drawing relies on
}

// Rolling history, one sample per horizontal pixel (oldest first).
struct TankHistory {
   float top[HISTORY_LEN];
   float upp[HISTORY_LEN];
   float low[HISTORY_LEN];
   float bot[HISTORY_LEN];
};
static TankHistory previous;
static float powers[HISTORY_LEN];
static float immersion_powers[HISTORY_LEN];
static float solar_powers[HISTORY_LEN];

// A history buffer that also knows how many real samples it holds, so a graph can skip the
// not-yet-filled part instead of drawing it as zeros.
struct Series {
   float v[HISTORY_LEN];
   int   count;                                   // samples received so far (capped at HISTORY_LEN)
   void push(float x) {
      if (!isfinite(x)) return;                   // never let NaN/inf reach the graph scaling
      pushSample(v, x);
      if (count < HISTORY_LEN) count++;
   }
   int first() const { return HISTORY_LEN - count; }   // index of the oldest valid sample
};
static Series anker_power_hist;    // W, + = discharging, - = charging
static Series anker_soc_hist;      // charge level, %
static Series ashp_power_hist;     // heat pump electrical power, kW
// What the heat pump was doing for each ashp_power_hist sample: 0 = neither bit set, else SPLIT_* + 1
// (see ashpSplitCategory). Same length and shifted together with ashp_power_hist, so the graph can colour
// each bar by activity.
static uint8_t ashp_cat_hist[HISTORY_LEN];
static int ashpSplitCategory();

// Tado history: every TADO_HIST_INTERVAL_MS the room temperatures and radiator on/off states are
// stored (temperature in tenths of a degree, 20 bytes per sample, about 2.9 KB in all).
struct TadoSample {
   int16_t  temp[ROOM_COUNT];     // 0.1 C, TADO_NO_DATA if the room has not reported yet
   uint32_t heating;              // heating level of room r (0..3) in bits 2r+1..2r
};
#define TADO_NO_DATA INT16_MIN
static_assert(ROOM_COUNT <= 16, "TadoSample::heating holds 16 rooms at 2 bits each");
static TadoSample tado_hist[TADO_HIST_SAMPLES];
static int        tado_hist_count = 0;               // valid samples, newest last
static bool       tado_temp_seen[ROOM_COUNT];        // a temperature has arrived for this room

// Outside temperature history: one sample every OUTSIDE_HIST_INTERVAL_MS, in whole degrees C (the heat
// pump only reports whole degrees, so one byte is enough). It is lost when the CYD restarts.
#define OUTSIDE_NO_DATA INT8_MIN
static int8_t outside_hist[OUTSIDE_HIST_SAMPLES];
static int    outside_hist_count = 0;                // valid samples, newest last

// Heat pump power estimated from the Midea current and voltage.
static float ashpPowerKw() {
   return (latest_data.midea_current * latest_data.midea_voltage * MIDEA_POWER_SCALE) / 1000.0f;
}

// Heat pump energy used today: the estimated power (ashpPowerKw) integrated over time. It resets at
// local midnight and is saved to flash now and then, so a reboot does not lose the day's total.
// Heat pump power and energy today split by what the unit is doing, from bits 2 and 4 of midea/power_mode:
// 4 = hot water, 2 = space heating, 6 = both bits set (the power cannot be split, so it is kept as its own line).
// Neither bit set (standby / off) is not counted. Shown on the info screen only.
enum { SPLIT_HW, SPLIT_HEAT, SPLIT_BOTH, SPLIT_COUNT };
static float       ashp_split_kwh[SPLIT_COUNT] = {0, 0, 0};
static int         ashp_split_day      = -1;      // local day (year * 1000 + day of year) the totals belong to
static float       ashp_split_kw       = 0;       // current power in the active category (0 in the others)
static int         ashp_split_active   = -1;      // SPLIT_* category the heat pump is in now, -1 = none

static float       ashp_kwh_today      = 0;
static int         ashp_kwh_day        = -1;      // local day (year * 1000 + day of year) the total belongs to
static bool        ashp_have_data      = false;   // a midea/current message has arrived
static uint32_t    ashp_last_update_ms = 0;       // when it last arrived
static Preferences prefs;

// Solar energy generated today: the SolarEdge power integrated over time, the same way as the heat
// pump total above (resets at local midnight, saved to flash now and then).
static float       solar_kwh_today      = 0;
static int         solar_kwh_day        = -1;     // local day (year * 1000 + day of year) the total belongs to
static bool        solar_have_data      = false;  // a solaredge message has arrived
static uint32_t    solar_last_update_ms = 0;      // when it last arrived

// Grid energy today (net: import positive, export negative): the mains power integrated over time, the
// same way as above. Replaces the roost/energy topic that roost.py used to publish.
static float       grid_kwh_today      = 0;
static int         grid_kwh_day        = -1;      // local day (year * 1000 + day of year) the total belongs to
static bool        grid_have_data      = false;   // a mains power message has arrived
static uint32_t    grid_last_update_ms = 0;       // when it last arrived
// Grid power has two sources. The Anker Smart Meter Gen 2 is the primary one (it measures closer to reality);
// the Tasmota mains monitor is the backup, used only while the meter has been silent for GRID_METER_TIMEOUT_MS.
static uint32_t    grid_meter_last_ms  = 0;       // when the last Anker meter reading arrived
static bool        grid_meter_seen     = false;   // an Anker meter reading has arrived since boot
static bool        grid_from_tasmota   = false;   // the latest accepted grid reading came from the backup

#define WATER_COLOURS 20
static uint16_t water_temp_colour_scale[WATER_COLOURS];

// Screen / scheduling state
static bool     data_dirty       = false;  // new data since the last redraw
static bool     have_data        = false;  // at least one MQTT message received
static bool     hold_active      = false;  // a touched screen is being held on display
static bool     dashboard_on_screen = false; // the dashboard (not a graph / info screen) is what is displayed
static float    ashp_fan_angle   = 0;      // rotation of the heat pump icon's fan blades, degrees
static uint32_t arrow_phase      = 0;      // animation position of the flowing dashes on the house overview arrows, in pixels
static bool     arrow_flowing    = false;  // the last house overview drawn had at least one animated arrow
static uint32_t hold_until       = 0;
static uint32_t last_redraw      = 0;
static bool     chicken_bed_time = false;

/////////////////////////////////////
// Small drawing helpers
/////////////////////////////////////
static void setBacklight(uint8_t level) {
   // 4095 = 2^12 - 1 (12 bit LEDC timer)
   ledcWrite(LEDC_CHANNEL_0, (uint32_t)level * 4095 / 255);
}

// Colour for a water temperature: 10 C (blue) .. 65 C (red).
static uint16_t tempColour(float t) {
   return water_temp_colour_scale[mapClip(t, 10, 65, WATER_COLOURS - 1, 0)];
}

// drawFastVLine that never passes a negative / off-screen length to the driver.
static void vline(int x, int y, int h, uint16_t colour) {
   if (h <= 0 || x < 0 || x >= SCREEN_W) return;
   if (y < 0) { h += y; y = 0; }
   if (y >= SCREEN_H) return;
   if (y + h > SCREEN_H) h = SCREEN_H - y;
   if (h > 0) tft.drawFastVLine(x, y, h, colour);
}

/////////////////////////////////////
// Sun / time of day
/////////////////////////////////////
struct SolarTimes {
   bool   valid;
   double sunrise;   // minutes after local midnight
   double sunset;
   double now;
   int    hour;
   int    minute;
};
static SolarTimes solar = {false, 0, 0, 0, 0, 0};

// Refresh `solar` from the system clock. Never blocks for long; returns false (and leaves
// solar.valid false) if NTP has not set the clock yet.
static bool updateSolarTimes() {
   struct tm t;
   if (!getLocalTime(&t, 100)) {
      solar.valid = false;
      return false;
   }
   // The clock follows BST/GMT, so derive the UTC offset from it every time.
   const int utc_offset = LOCAL_STANDARD_UTC_OFFSET + (t.tm_isdst > 0 ? 1 : 0);
   sun.setTZOffset(utc_offset);
   sun.setCurrentDate(1900 + t.tm_year, t.tm_mon + 1, t.tm_mday);   // SunSet months are 1-12
   solar.sunrise = sun.calcSunrise();
   solar.sunset  = sun.calcSunset();
   solar.now     = t.tm_hour * 60 + t.tm_min;
   solar.hour    = t.tm_hour;
   solar.minute  = t.tm_min;
   solar.valid   = !(isnan(solar.sunrise) || isnan(solar.sunset));
   LOGF("time=%02d:%02d sunrise=%.0f sunset=%.0f (utc offset %d)\n",
        t.tm_hour, t.tm_min, solar.sunrise, solar.sunset, utc_offset);
   return solar.valid;
}

static bool isChickenBedTime(const SolarTimes& s) {
   return s.valid &&
          s.now > s.sunset + CHICKEN_AFTER_SUNSET &&
          s.now < s.sunset + CHICKEN_FLASH_TIME;
}

static bool isBacklightTime(const SolarTimes& s) {
   if (!s.valid) return true;                                  // no clock yet: stay on
   if (s.now > s.sunset  + DISPLAY_AFTER_SUNSET)  return false; // late
   if (s.now < s.sunrise + DISPLAY_AFTER_SUNRISE) return false; // early
   return true;
}

/////////////////////////////////////
// Widgets
/////////////////////////////////////
static void TadoDraw() {
   #define TADO_COLOURS 6
   static const uint16_t colour_bar[TADO_COLOURS] = {TFT_DARKCYAN, TFT_CYAN, TFT_MAGENTA, TFT_ORANGE, TFT_RED, TFT_WHITE};
   const float MIN_TEMP = 16;
   const float MAX_TEMP = 22;

   sprite_tado.fillScreen(TFT_BLACK);
   sprite_tado.drawRect(0, 0, (30 * 5) + 2, 62, TFT_WHITE);
   for (int i = 0; i < ROOM_COUNT; i++) {
      const float t = latest_data.tado_current_temperature[i];
      const int colour_index = constrain(mapClip(t, MIN_TEMP, MAX_TEMP, 0, TADO_COLOURS), 0, TADO_COLOURS - 1);

      const int x = i <= 4 ? (30 * i) + 2 : ((i - 5) * 30) + 15;
      const int y = i <= 4 ? 2 : 30 + 2;

      if (tado_stale[i]) {                       // no recent temperature from this room
         sprite_tado.fillRect(x, y, 28, 28, TFT_BLACK);
         sprite_tado.drawRect(x, y, 28, 28, TFT_RED);
         drawStaleMark(sprite_tado, x + 7, y + 1);
         continue;
      }
      sprite_tado.fillRect(x, y, 28, 28, colour_bar[colour_index]);
      if (i != KITCHEN_INDEX) {
         const int width = mapClip(latest_data.tado_valve[i], 0, 100, 0, 27);
         sprite_tado.fillRect(x + 1, y + 1, 26, 5, TFT_BLACK);
         sprite_tado.fillRect(x + 1, y + 1, width, 5, TFT_RED);
      }
      // Black text on the cyan background, white elsewhere.
      sprite_tado.setTextColor(colour_index == 1 ? TFT_BLACK : TFT_WHITE, colour_bar[colour_index]);
      sprite_tado.drawString(ROOMS[i].label, x + 2, y + 8, 2);
   }
   sprite_tado.pushSprite(TADO_X, TADO_Y, TFT_TRANSPARENT);
}

// The heat pump icon (icon_ashp.png) has an empty fan ring centred on pixel (22, 22), inner radius about 14.
// The four black blades are drawn on top at the given angle (they repeat every 90 degrees).
static void drawAshpFan(TFT_eSprite& spr, float angle_deg) {
   const float cx = 22, cy = 22;
   // One blade as a polygon: (radius in pixels, angle offset in radians) from the hub, turning clockwise
   static const float blade[5][2] = {{2.5f, 0.0f}, {9.0f, -0.30f}, {11.5f, 0.15f}, {10.5f, 0.55f}, {5.5f, 0.55f}};
   for (int k = 0; k < 4; k++) {
      const float a = (angle_deg + 90.0f * k) * (float)M_PI / 180.0f;
      int x[5], y[5];
      for (int i = 0; i < 5; i++) {
         x[i] = (int)lroundf(cx + blade[i][0] * cosf(a + blade[i][1]));
         y[i] = (int)lroundf(cy + blade[i][0] * sinf(a + blade[i][1]));
      }
      spr.fillTriangle(x[0], y[0], x[1], y[1], x[2], y[2], TFT_BLACK);
      spr.fillTriangle(x[0], y[0], x[2], y[2], x[3], y[3], TFT_BLACK);
      spr.fillTriangle(x[0], y[0], x[3], y[3], x[4], y[4], TFT_BLACK);
   }
   spr.fillCircle((int)cx, (int)cy, 2, TFT_BLACK);                  // hub
   spr.drawPixel((int)cx, (int)cy, TFT_WHITE);
}

static void Ashp_Draw(float ashp_power, float ashp_energy_today) {
   static const uint16_t colour_bar[5] = {TFT_GREENYELLOW, TFT_YELLOW, TFT_ORANGE, TFT_RED, TFT_RED};
   char buf[24];

   sprite_ashp.fillScreen(TFT_BLACK);
   sprite_ashp.pushImage(0, 0, icon_ashp_width, icon_ashp_height, icon_ashp_img);
   drawAshpFan(sprite_ashp, ashp_fan_angle);

   {
      // const float MAX_POWER = 2000;
      // const int colour_index = constrain(mapClip(ashp_power, 0, MAX_POWER, 0, 5), 0, 4);
      // if (ashp_power > 100)
      //    sprite_ashp.fillCircle(21, 22, 15, colour_bar[colour_index]);

      const float MAX_ENERGY = 1.5;
      const float power_estimate = ashpPowerKw();
      const int height = mapClip(power_estimate, 0, MAX_ENERGY, 0, 30);
      const int colour_index = constrain(mapClip(power_estimate, 0, MAX_ENERGY, 0, 5), 0, 4);
      sprite_ashp.fillRect(45, 37 - height, 9, height, colour_bar[colour_index]);

      snprintf(buf, sizeof buf, "%.1f KW",power_estimate);
      sprite_ashp.drawString(buf, 0, 29 + 16, 2);

      snprintf(buf, sizeof buf, "%.1f KWh", ashp_energy_today);     // energy used today, under the power
      sprite_ashp.drawString(buf, 0, 29 + 16 + 16, 2);

      //snprintf(buf, sizeof buf, "%.1f C", latest_data.midea_target_temperature);
      //sprite_ashp.drawString(buf, 0, 29 + 16+ 17 , 2);
   }
   if (source_stale[SRC_ASHP]) drawStaleMark(sprite_ashp, 56, 0);
   sprite_ashp.pushSprite(ASHP_X, ASHP_Y, TFT_TRANSPARENT);
}

// Colour of the heater element for a given immersion power: white when off, then green, yellow,
// orange and red in four equal bands up to IMMERSION_MAX_POWER_W.
static uint16_t immersionColour(float watts) {
   static const uint8_t rgb[5][3] = {{ 70,  70,  70}, // Grey
                                     {145, 255,   0}, // green
                                     {252, 207,  47}, // yellow
                                     {255, 138,   0}, // orange
                                     {255, 0,     0}};// red
   int band = 0;
   if (watts > 10)   // also false for NaN
      band = 1 + constrain((int)(4.0f * watts / IMMERSION_MAX_POWER_W), 0, 3);
   return tft.color565(rgb[band][0], rgb[band][1], rgb[band][2]);
}

// Draw a black & white icon with its white replaced by `tint`. The icon's brightness is used as
// a mask, so the anti-aliased edge pixels blend smoothly; black pixels are left as they are
// (the sprite is cleared to black first). `img` is the byte-swapped RGB565 data produced by
// convert_images.py.
static void drawTintedIcon(TFT_eSprite& spr, int x0, int y0, int w, int h, const uint16_t* img, uint16_t tint) {
   const int tr = (tint >> 11) & 0x1F, tg = (tint >> 5) & 0x3F, tb = tint & 0x1F;
   for (int j = 0; j < h; j++) {
      for (int i = 0; i < w; i++) {
         const uint16_t p = img[j * w + i];
         const int level = (uint16_t)((p << 8) | (p >> 8)) & 0x1F;    // blue channel of the true RGB565 value, 0..31
         if (level == 0) continue;
         spr.drawPixel(x0 + i, y0 + j, (uint16_t)(((tr * level / 31) << 11) | ((tg * level / 31) << 5) | (tb * level / 31)));
      }
   }
}

static void ImmersionDraw(void){

   sprite_immersion.fillScreen(TFT_BLACK);
   float p= latest_data.immersion_power;
   // p=rand()%(int)(IMMERSION_MAX_POWER_W); // for testing
   drawTintedIcon(sprite_immersion, 0, 0, icon_heater_width, icon_heater_height, icon_heater_img,
                  immersionColour(p));
   {
      char buf[24];
      sprite_immersion.setTextColor(TFT_WHITE, TFT_BLACK);
      snprintf(buf, sizeof buf, "%.2f KW", p / 1000.0f);
      sprite_immersion.drawString(buf, 0, 25, 2);
      snprintf(buf, sizeof buf, "%.2f KWh", latest_data.hotwater_kwh);
      sprite_immersion.drawString(buf, 0, 25 + 13, 2);
   }
   if (source_stale[SRC_IMMERSION]) drawStaleMark(sprite_immersion, 52, 0);
   sprite_immersion.pushSprite(IMMERSION_X, IMMERSION_Y, TFT_TRANSPARENT);
}


static void Battery_Draw(float battery_power, float battery_energy) {
   LOGF("Battery_Draw: battery_power=%.2f battery_energy=%.2f\n", battery_power, battery_energy);
   sprite_battery.fillScreen(TFT_BLACK);
   sprite_battery.pushImage(0, 0, icon_battery_width, icon_battery_height, icon_battery_img);
   {
      char buf[24];
      snprintf(buf, sizeof buf, "%.2f KW", battery_power);
      sprite_battery.drawString(buf, 0, 45 +  0, 2);
      snprintf(buf, sizeof buf, "%.2f KWh", battery_energy);
      sprite_battery.drawString(buf, 0, 45 + 18, 2);
   }
   {
      static const uint16_t colour_bar[5] = {TFT_RED, TFT_ORANGE, TFT_YELLOW, TFT_GREENYELLOW,  TFT_GREEN};
      const float MAX_ENERGY = 5.00;
      const int BAR_SIZE = 36;
      const int width = mapClip(battery_energy, 0, MAX_ENERGY, 0, BAR_SIZE);
      const int colour_index = constrain(mapClip(battery_energy, 0, MAX_ENERGY, 0, 5), 0, 4);
      
      sprite_battery.fillRect(13, 25, BAR_SIZE,   14, TFT_LIGHTGREY);
      sprite_battery.fillRect(13, 25, width,      14, colour_bar[colour_index]);
   }

   if (source_stale[SRC_BATTERY]) drawStaleMark(sprite_battery, 54, 14);
   sprite_battery.pushSprite(BATTERY_X, BATTERY_Y, TFT_TRANSPARENT);
}




#if SHOW_ENERGY_BAR
static void Energy(float energy) {
   const uint32_t colour = energy > 0 ? TFT_RED : TFT_GREEN;
   const int width = constrain((int)fabsf(energy / 30 * 100), 0, 100);
   char e[10];
   snprintf(e, sizeof e, "%.1f", fabsf(energy));

   sprite_energy.fillScreen(TFT_BLACK);
   sprite_energy.fillRect(0, 0, 100, 30, TFT_DARKGREY);
   sprite_energy.fillRect(0, 0, width, 30, colour);
   sprite_energy.setTextColor(colour, TFT_BLACK);
   sprite_energy.drawString(e, 101, 0, 4);
   sprite_energy.setTextColor(TFT_WHITE, TFT_BLACK);
   sprite_energy.drawString("kWh", 143, 15, 1);
   sprite_energy.pushSprite(ENERGY_X, ENERGY_Y, TFT_TRANSPARENT);
}
#endif

// Colour of the thermometer for the outside temperature: blue when freezing, then through green and
// yellow to orange and red (the colours are listed below, with the temperature each one covers).
static uint16_t outsideColour(float t) {
   static const uint8_t rgb[6][3] = {{  0, 170, 255},   // bright cyan blue: 
                                     { 90, 150, 255},   // light blue:
                                     {145, 255,   0},   // lime green:       
                                     {252, 207,  47},   // yellow:           
                                     {255, 138,   0},   // orange:           
                                     {255,   0,   0}};  // red:              
   int band = 5;
   if      (t <= 4)  band = 0;      // freezing
   else if (t < 10)  band = 1;      // cold
   else if (t < 16)  band = 2;      // mild
   else if (t < 22)  band = 3;      // warm
   else if (t < 28)  band = 4;      // hot 
                                    // very hot
   return tft.color565(rgb[band][0], rgb[band][1], rgb[band][2]);
}

// Outside temperature: a thermometer icon coloured by the temperature, and the value beside it.
static void OutsideDraw() {
   char buf[12];
   sprite_outside.fillScreen(TFT_BLACK);
   const bool known = !isnan(latest_data.outside_temp);
   drawTintedIcon(sprite_outside, 0, 1, icon_thermometer_width, icon_thermometer_height, icon_thermometer_img,
                  known ? outsideColour(latest_data.outside_temp) : TFT_DARKGREY);
   if (known) snprintf(buf, sizeof buf, "%d", (int)lroundf(latest_data.outside_temp));
   else       snprintf(buf, sizeof buf, "--");
   sprite_outside.setTextColor(TFT_WHITE, TFT_BLACK);
   const int x = icon_thermometer_width + 3;
   sprite_outside.drawString(buf, x, 7, 4);
   sprite_outside.drawString("C", x + sprite_outside.textWidth(buf, 4) + 2, 9, 2);
   if (source_stale[SRC_ASHP]) drawStaleMark(sprite_outside, OUTSIDE_W - 14, 0);   // same source as the heat pump
   sprite_outside.pushSprite(OUTSIDE_X, OUTSIDE_Y, TFT_TRANSPARENT);
}

// ---- Time until the top of the tank reaches (heat pump target - TANK_ETA_MARGIN_C) ----
// The top probe is sampled every TANK_ETA_SAMPLE_MS into a window of TANK_ETA_WINDOW_SAMPLES. A least-squares line
// through the window gives the heating rate (C per minute), and minutes = (goal - top) / rate. Nothing is drawn once
// the goal is reached, when hot water is not enabled on the heat pump, or while the tank data is stale. "--" is drawn
// while hot water is wanted but the top is not rising yet (the heat enters low in the tank, so the top probe lags the
// start of a heating run by about half an hour, and it also stays flat or falls while hot water is being drawn off).
static float tank_eta_hist[TANK_ETA_WINDOW_SAMPLES];
static int   tank_eta_count = 0;                      // valid samples, newest last

enum TankEtaKind { ETA_NONE, ETA_WAIT, ETA_MINUTES, ETA_LONG };
struct TankEta { TankEtaKind kind; int minutes; };

static TankEta tankEta() {
   TankEta eta = {ETA_NONE, 0};
   const bool  hw_on = (((int)latest_data.midea_power_mode) & 4) != 0;   // bit 2 of power_mode = hot water enabled
   const float goal  = latest_data.midea_target_temperature - TANK_ETA_MARGIN_C;
   const float top   = latest_data.hot_water_tank_top;
   if (!hw_on || !source_seen[SRC_TANK] || source_stale[SRC_TANK] || top <= 0.0f) return eta;
   if (top >= goal) return eta;                       // target reached: nothing is shown

   eta.kind = ETA_WAIT;
   const int n = tank_eta_count;
   if (n < TANK_ETA_MIN_SAMPLES) return eta;

   const float dt = TANK_ETA_SAMPLE_MS / 60000.0f;    // minutes between samples
   float sx = 0, sy = 0, sxy = 0, sxx = 0;
   for (int i = 0; i < n; i++) {
      const float x = i * dt, y = tank_eta_hist[i];
      sx += x; sy += y; sxy += x * y; sxx += x * x;
   }
   const float denom = n * sxx - sx * sx;
   if (denom <= 0.0f) return eta;
   const float slope = (n * sxy - sx * sy) / denom;   // C per minute
   if (slope * (n - 1) * dt < TANK_ETA_MIN_RISE_C) return eta;   // flat or falling: keep "--"

   const float minutes = (goal - top) / slope;
   if (minutes > TANK_ETA_MAX_MIN) { eta.kind = ETA_LONG; return eta; }
   eta.kind = ETA_MINUTES;
   eta.minutes = (int)lroundf(minutes);
   if (eta.minutes < 1) eta.minutes = 1;
   return eta;
}

// Take one top-probe sample every TANK_ETA_SAMPLE_MS; redraw when the estimate changes.
static void updateTankEta(uint32_t now) {
   static uint32_t last_ms = 0;
   static bool     started = false;
   static TankEta  shown   = {ETA_NONE, 0};
   if (started && (now - last_ms) < TANK_ETA_SAMPLE_MS) return;
   started = true;
   last_ms = now;

   if (!source_seen[SRC_TANK] || source_stale[SRC_TANK] || latest_data.hot_water_tank_top <= 0.0f) {
      tank_eta_count = 0;                             // no trustworthy data: start the window again
   } else {
      if (tank_eta_count == TANK_ETA_WINDOW_SAMPLES) {
         memmove(&tank_eta_hist[0], &tank_eta_hist[1], (TANK_ETA_WINDOW_SAMPLES - 1) * sizeof(float));
         tank_eta_count--;
      }
      tank_eta_hist[tank_eta_count++] = latest_data.hot_water_tank_top;
   }

   const TankEta eta = tankEta();
   if (eta.kind != shown.kind || eta.minutes != shown.minutes) {
      shown = eta;
      data_dirty = true;
   }
}

// Centred text with a one pixel black shadow, so it reads on any layer colour.
static void drawTankEtaText(const char* text, int y, int font) {
   sprite_tank.setTextDatum(TC_DATUM);
   sprite_tank.setTextColor(TFT_BLACK);
   sprite_tank.drawString(text, TANK_W / 2 + 1, y + 1, font);
   sprite_tank.setTextColor(TFT_WHITE);
   sprite_tank.drawString(text, TANK_W / 2, y, font);
   sprite_tank.setTextDatum(TL_DATUM);
}

static void HotWater() {
   const float values[4] = {
      latest_data.hot_water_tank_top,
      latest_data.hot_water_tank_upper,
      latest_data.hot_water_tank_lower,
      latest_data.hot_water_tank_bottom
   };
   char buf[24];

   sprite_tank.fillScreen(TFT_BLACK);

   // Heat pump hot water target (small text above the tank). Hot water is enabled by bit 2 of power_mode.
   sprite_tank.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
   sprite_tank.drawString("HW target", 3, 2, 1);
   if (((int)latest_data.midea_power_mode & 4) != 0)
      snprintf(buf, sizeof buf, "%d C", (int)(latest_data.midea_target_temperature + 0.5f));
   else
      snprintf(buf, sizeof buf, "Off");
   sprite_tank.setTextColor(TFT_WHITE, TFT_BLACK);
   sprite_tank.drawString(buf, 3, 12, 2);

   for (int layer = 0; layer < 4; layer++) {
      const int y = TANK_LABEL_H + TANK_LAYER_H * layer;
      const uint16_t colour = tempColour(values[layer]);
      sprite_tank.fillRect(0, y, TANK_W, TANK_LAYER_H, colour);
      if (layer == 0 || layer == 3) {   // only the top and bottom temperatures are printed
         snprintf(buf, sizeof buf, "%.1f", values[layer]);
         sprite_tank.setTextColor(TFT_WHITE, colour);
         sprite_tank.drawString(buf, 5, y + 6, 4);
      }
   }
   
   // Minutes until the top reaches the target (minus a margin), over the two middle layers, which carry no text.
   const TankEta eta = tankEta();
   if (eta.kind != ETA_NONE) {
      const int y = TANK_LABEL_H + 2 * TANK_LAYER_H - 22;       // the block is centred on the boundary of the middle layers
      if (eta.kind == ETA_MINUTES) {
         snprintf(buf, sizeof buf, "~%d", eta.minutes);
         drawTankEtaText(buf, y, 4);
         drawTankEtaText("min", y + 26, 2);
      } else if (eta.kind == ETA_LONG) {
         drawTankEtaText(">2h", y + 6, 4);
      } else {
         drawTankEtaText("--", y + 6, 4);
      }
      sprite_tank.setTextColor(TFT_WHITE, TFT_BLACK);           // the sprite's default, which later drawing relies on
   }

   // moved to immersion drawing function
   // sprite_tank.setTextColor(TFT_WHITE, TFT_BLACK);
   // snprintf(buf, sizeof buf, "%.2f KW", latest_data.immersion_power / 1000.0f);
   // sprite_tank.drawString(buf, 2, 166, 2);
   // snprintf(buf, sizeof buf, "%.2f KWh", latest_data.hotwater_kwh);
   // sprite_tank.drawString(buf, 2, 166 + 13, 2);
   // sprite_tank.drawRect(0, 0, 60, 41 * 4, TFT_WHITE);

   // if (latest_data.plug_heater == 1)
   //    sprite_tank.pushImage(15, 70, icon_plug_width, icon_plug_height, icon_plug_img);

   if (source_stale[SRC_TANK]) drawStaleMark(sprite_tank, 23, TANK_LABEL_H + 97);
   sprite_tank.pushSprite(TANK_X, TANK_Y, TFT_TRANSPARENT);
}

uint16_t PowerToColour(float p_watts) {
   p_watts = fabsf(p_watts);       // charging / exporting power is negative: colour follows the magnitude
   if(p_watts< 250) {
      return TFT_DARKGREY;
   } else if(p_watts < 500) {
      return TFT_GREEN;
   } else if(p_watts < 1000) {
      return TFT_GREENYELLOW;
   } else if(p_watts < 1500) {
      return TFT_YELLOW;
   } else if(p_watts < 2000) {
      return TFT_ORANGE;
   } 
   return TFT_RED; //greater than 2000W 
}
uint16_t PowerToSize(float p_watts) {
   p_watts = fabsf(p_watts);
   if(p_watts< 250) {
      return 1;
   } else if(p_watts < 400) {
      return 2;
   } else if(p_watts < 800) {
      return 3;
   } else if(p_watts < 1500) {
      return 4;
   } else if(p_watts < 2000) {
      return 5;
   } else if(p_watts < 3000) {
      return 6;
   } else {
      return 7;
   }
}

#include <TFT_eSPI.h>
#include <cmath>

void drawArrowLine(TFT_eSPI &tft, int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t width, uint16_t color, bool enable_arrow_head, int32_t phase = -1);

// Colour at about 40% brightness (RGB565 channels scaled), used for the line behind the moving dashes.
static uint16_t dimColour(uint16_t c) {
    const uint16_t r = ((c >> 11) & 0x1F) * 2 / 5;
    const uint16_t g = ((c >> 5)  & 0x3F) * 2 / 5;
    const uint16_t b = (c & 0x1F) * 2 / 5;
    return (r << 11) | (g << 5) | b;
}

// Draws a line from A to B with an optional arrowhead at B. With phase < 0 the line is solid.
// With phase >= 0 the line is drawn dim and bright dashes of the same colour travel along it from
// A towards B: increasing `phase` (in pixels) moves them forward. Width and colour are unchanged,
// so they still show the size of the power.
void drawArrowLine(TFT_eSPI &tft, int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t width, uint16_t color, bool enable_arrow_head, int32_t phase) {
    // Calculate direction vector from start (A) to end (B)
    float dx = (float)(bx - ax);
    float dy = (float)(by - ay);
    float len = sqrt(dx * dx + dy * dy);

    if (len == 0.0f) return; // Prevent division by zero if start and end are identical

    // Unit vector along the line
    float ux = dx / len;
    float uy = dy / len;

    // Perpendicular unit vector for line thickness and arrowhead wings
    float px = -uy;
    float py = ux;

    // 1. Draw the wide line (supports widths 1 to 5 cleanly)
    const bool flowing = phase >= 0;
    const uint16_t base_colour = flowing ? dimColour(color) : color;
    for (int i = 0; i < width; ++i) {
        float offset = i - (width - 1) / 2.0f;
        int32_t ox = (int32_t)round(px * offset);
        int32_t oy = (int32_t)round(py * offset);
        tft.drawLine(ax + ox, ay + oy, bx + ox, by + oy, base_colour);

        if (flowing) {
            // Bright dashes: dash length and spacing grow with the line width
            const int32_t dash   = 5 + width;
            const int32_t period = dash * 5 / 2;
            for (float t = (float)(phase % period) - period; t < len; t += period) {
                const float t0 = t < 0 ? 0 : t;
                const float t1 = (t + dash) > len ? len : (t + dash);
                if (t1 <= t0) continue;
                tft.drawLine(ax + ox + (int32_t)round(ux * t0), ay + oy + (int32_t)round(uy * t0),
                             ax + ox + (int32_t)round(ux * t1), ay + oy + (int32_t)round(uy * t1), color);
            }
        }
    }

    // 2. Draw arrowhead only if enabled
    if (enable_arrow_head) {
        // Scale arrowhead dimensions dynamically based on line width
        float arrow_len   = width * 3.5f + 4.0f;   // Length from tip to base
        float arrow_width = width * 2.0f + 3.0f;   // Half-width spread of the wings

        // Find the base center point of the arrowhead backwards from tip (B)
        float cx = bx - ux * arrow_len;
        float cy = by - uy * arrow_len;

        // Calculate the two wing tips of the arrowhead perpendicular to the line
        int32_t wing1_x = (int32_t)round(cx + px * arrow_width);
        int32_t wing1_y = (int32_t)round(cy + py * arrow_width);
        int32_t wing2_x = (int32_t)round(cx - px * arrow_width);
        int32_t wing2_y = (int32_t)round(cy - py * arrow_width);

        // Draw the solid filled arrowhead triangle pointing at (bx, by)
        tft.fillTriangle(bx, by, wing1_x, wing1_y, wing2_x, wing2_y, color);
    }
}
// Animation phase for an arrow carrying p watts: -1 (static) when it is idle, otherwise the current
// phase of the flowing dashes. Also records that something is flowing so animateArrows keeps running.
static int32_t arrowPhase(float p) {
   if (!(fabsf(p) > ARROW_ANIM_MIN_W)) return -1;               // idle (also false for NaN)
   arrow_flowing = true;
   return (int32_t)(arrow_phase & 0x7FFFFFFF);
}


static void drawHouseOverview() {
   const int GRID_Y  = 36;   // top of the grid icon in the house overview; power and today's energy go above it
   const int SOLAR_Y = 96;   // top of the sun icon in the house overview; power and today's energy go below it

   arrow_flowing = false;
   sprite_power.setTextColor(TFT_WHITE, TFT_BLACK);

   sprite_power.fillScreen(TFT_BLACK);
   {
      char buf[24];
      sprite_power.pushImage(5,  GRID_Y,  icon_grid_width, icon_grid_height, icon_grid_img);
      snprintf(buf, sizeof buf, "%.2f KW", latest_data.power/1000.0f);
      sprite_power.drawString(buf, 5, 2, 2);

      snprintf(buf, sizeof buf, "%.1f KWh", grid_kwh_today);        // net energy today (negative = exported), under the power
      sprite_power.drawString(buf, 5, 2 + 16, 2);
   }
   {
      char buf[24];
      sprite_power.pushImage(5, SOLAR_Y, icon_sun_width, icon_sun_height, icon_sun_img);
      snprintf(buf, sizeof buf, "%.2f KW", latest_data.solaredge_power / 1000.0f);
      sprite_power.drawString(buf, 5, SOLAR_Y + 30, 2);

      snprintf(buf, sizeof buf, "%.1f KWh", solar_kwh_today);       // energy generated today, under the power
      sprite_power.drawString(buf, 5, SOLAR_Y + 30 + 16, 2);
   } 
   
   const int HOUSE_X = 80;
   const int HOUSE_Y = 60;
   sprite_power.pushImage(HOUSE_X,  HOUSE_Y,  icon_house_width,icon_house_height ,icon_house_img);
   
   if (latest_data.power > 0) {
      //Import
      const float p = latest_data.power;
      const bool enable_arrow_head = p>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power,35      ,GRID_Y + 7, HOUSE_X-2,HOUSE_Y+16-8,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   } else {
      //Export
      const float p = latest_data.power;
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power,HOUSE_X-2,HOUSE_Y+16-8, 35      ,GRID_Y + 7,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   }
   {
      const float p = latest_data.solaredge_power;
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power, 35      ,SOLAR_Y + 10, HOUSE_X-2,HOUSE_Y+16+8,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   }
   {
      const float p = (latest_data.midea_current*latest_data.midea_voltage *MIDEA_POWER_SCALE);///1000.0f; 
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power, HOUSE_X+32,HOUSE_Y+16-8, 159    ,ASHP_Y + 20,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   }
   const int arrow_end_x = 159;
   const int arrow_end_y = 105;
   if( latest_data.anker_power < 0) {
      //Charge
      const float p = latest_data.anker_power;
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power, HOUSE_X+32,HOUSE_Y+16+8, arrow_end_x    ,arrow_end_y    ,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   } else {
      //Discharge
      const float p = latest_data.anker_power;
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power, arrow_end_x    ,arrow_end_y    , HOUSE_X+32,HOUSE_Y+16+8,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   }
   {
      int arrow_end_x = 159;
      int arrow_end_y = 150;
      const float p = (150); 
      const bool enable_arrow_head = fabsf(p)>100; // Only show arrow head if power is significant
      drawArrowLine(sprite_power, HOUSE_X+32,HOUSE_Y+16+8, arrow_end_x    ,arrow_end_y    ,  PowerToSize(p), PowerToColour(p),enable_arrow_head, arrowPhase(p) );
   }
   


   if (source_stale[SRC_GRID])  drawStaleMark(sprite_power, 70, 0);
   else if (grid_from_tasmota) {                       // a small orange "T": the Tasmota backup is in use
      sprite_power.setTextColor(TFT_ORANGE, TFT_BLACK);
      sprite_power.drawString("T", 70, 2, 2);
      sprite_power.setTextColor(TFT_WHITE, TFT_BLACK);
   }
   if (source_stale[SRC_SOLAR]) drawStaleMark(sprite_power, 70, SOLAR_Y + 28);
   sprite_power.pushSprite(POWER_X, POWER_Y, TFT_TRANSPARENT);
   return;
   
}

static void drawDashboard() {
   drawHouseOverview();
   HotWater();
#if SHOW_ENERGY_BAR
   Energy(grid_kwh_today);
#endif
   TadoDraw();
   Ashp_Draw(latest_data.ashp_power, ashp_kwh_today);
   Battery_Draw(latest_data.anker_power/1000.0, (latest_data.anker_energy/100.0) * 5.0f); // convert to KWh
   ImmersionDraw();
   OutsideDraw();
}

/////////////////////////////////////
// Full-screen views (selected by touch)
/////////////////////////////////////
static void PowersGraph() {
   const int P_MIN = -2000;
   const int P_MAX = 4000;
   char label[12];

   // Grid lines
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   for (int p = P_MIN; p < P_MAX; p += 500) {
      const int y = mapClip(p, P_MIN, P_MAX, GRAPH_HEIGHT, 0);
      tft.drawFastHLine(0, y, SCREEN_W, p == 0 ? TFT_WHITE : TFT_DARKGREY);
      if (p % 1000 == 0) {
         snprintf(label, sizeof label, "%.2f", p / 1000.0f);
         tft.drawString(label, 5, y - 10, 2);
      }
   }
   for (int i = 0; i < HISTORY_LEN; i++) {
      if ((HISTORY_LEN - 1 - i) % 60 == 0)
         vline(i, 0, GRAPH_HEIGHT, TFT_DARKGREY);
   }
   // Key
   tft.setTextColor(TFT_YELLOW, TFT_BLACK, false); tft.drawString("Solar",  15 + 0 * 50, 3, 2);
   tft.setTextColor(TFT_ORANGE, TFT_BLACK, false); tft.drawString("HW",     15 + 1 * 50, 3, 2);
   tft.setTextColor(TFT_GREEN,  TFT_BLACK, false); tft.drawString("Export", 15 + 2 * 50, 3, 2);
   tft.setTextColor(TFT_RED,    TFT_BLACK, false); tft.drawString("Import", 15 + 3 * 50, 3, 2);

   // One vertical line per sample
   const int zero_y = mapClip(0, P_MIN, P_MAX, GRAPH_HEIGHT, 0);
   for (int i = 0; i < HISTORY_LEN; i++) {
      const int  h_solar  = mapClip(solar_powers[i], P_MIN, P_MAX, GRAPH_HEIGHT, 0);
      const int  h_power  = mapClip(powers[i],       P_MIN, P_MAX, GRAPH_HEIGHT, 0);
      const bool solar_on = solar_powers[i] > 10;

      if (h_power > h_solar) {
         // power first, then solar on top
         vline(i, h_power, zero_y - h_power, TFT_RED);
         if (solar_on) vline(i, h_solar, zero_y - h_solar, TFT_YELLOW);
      } else {
         if (solar_on) vline(i, h_solar, zero_y - h_solar, TFT_YELLOW);
         vline(i, h_power, zero_y - h_power, TFT_RED);
      }
      vline(i, h_solar, 2, TFT_YELLOW);

      if (powers[i] < 0)   // exporting
         vline(i, zero_y, h_power - zero_y, TFT_GREEN);

      if (immersion_powers[i] > 10) {
         const int h_immer = mapClip(immersion_powers[i], P_MIN, P_MAX, GRAPH_HEIGHT, 0);
         vline(i, h_immer, 5, TFT_ORANGE);
      }
   }
}

static void HotGraph() {
   char label[16];
   for (int t = 0; t < 100; t += 10)
      tft.drawFastHLine(0, mapClip(t, 0, 100, GRAPH_HEIGHT, 0), SCREEN_W, TFT_DARKGREY);
   for (int i = 0; i < HISTORY_LEN; i++) {
      if ((HISTORY_LEN - 1 - i) % 90 == 0)
         vline(i, 0, GRAPH_HEIGHT, TFT_DARKGREY);
   }
   for (int i = 0; i < HISTORY_LEN; i++) {
      const int y = mapClip(previous.top[i], 0, 100, GRAPH_HEIGHT, 0);
      vline(i, y, GRAPH_HEIGHT - y, tempColour(previous.top[i]));
      tft.drawPixel(i, y, TFT_RED);
      if ((HISTORY_LEN - 1 - i) % 60 == 0) {
         tft.drawPixel(i, GRAPH_HEIGHT + 2, TFT_WHITE);
         tft.drawPixel(i, GRAPH_HEIGHT + 3, TFT_WHITE);
      }
   }
   for (int i = 0; i < HISTORY_LEN; i++) {
      tft.drawPixel(i, mapClip(previous.upp[i], 0, 100, GRAPH_HEIGHT, 0), TFT_WHITE);
      tft.drawPixel(i, mapClip(previous.low[i], 0, 100, GRAPH_HEIGHT, 0), TFT_WHITE);
      tft.drawPixel(i, mapClip(previous.bot[i], 0, 100, GRAPH_HEIGHT, 0), TFT_WHITE);
   }
   tft.setTextColor(TFT_WHITE, TFT_BLACK);
   const float latest[4] = {latest_data.hot_water_tank_top, latest_data.hot_water_tank_upper,
                            latest_data.hot_water_tank_lower, latest_data.hot_water_tank_bottom};
   for (int k = 0; k < 4; k++) {
      snprintf(label, sizeof label, "%.2f", latest[k]);
      tft.drawString(label, 5, 20 + 40 * k, 2);
   }
   tft.drawFastHLine(0, GRAPH_HEIGHT + 1, SCREEN_W, TFT_WHITE);
}

// History of the Anker battery. Power is a line either side of a zero line: above it the battery
// is charging (green), below it discharging (orange), auto-scaled in 500 W steps. The charge level
// is a bar graph on a 0-100 % scale behind it, so the zero line lines up with 50 %.
// Note: anker_power is negative while charging, so it is negated for plotting.
static void AnkerGraph() {
   char label[16];

   // Symmetric power range, rounded up to the next 500 W (never less than 500 W).
   float peak = 0;
   for (int i = anker_power_hist.first(); i < HISTORY_LEN; i++) {
      const float a = fabsf(anker_power_hist.v[i]);
      if (a > peak) peak = a;
   }
   const float range = peak <= 500 ? 500 : ceilf(peak / 500) * 500;   // W

   // Charge level bars, drawn first so everything else stays visible on top of them
   for (int i = anker_soc_hist.first(); i < HISTORY_LEN; i++) {
      const int y = mapClip(anker_soc_hist.v[i], 0, 100, GRAPH_HEIGHT, 0);
      vline(i, y, GRAPH_HEIGHT - y, TFT_DARKCYAN);
   }

   // Grid: +range (charging), +range/2, 0, -range/2, -range (discharging), and a vertical line
   // every 60 samples
   for (int k = -2; k <= 2; k++) {
      const int y = mapClip(range * k / 2, -range, range, GRAPH_HEIGHT, 0);
      tft.drawFastHLine(0, y, SCREEN_W, k == 0 ? TFT_WHITE : TFT_DARKGREY);
   }
   for (int i = 0; i < HISTORY_LEN; i++) {
      if ((HISTORY_LEN - 1 - i) % 60 == 0)
         vline(i, 0, GRAPH_HEIGHT, TFT_DARKGREY);
   }

   // Power line (consecutive samples joined so steep changes stay connected, never thinner than 2 px).
   // Colour follows the side of the zero axis each pixel is on: above = green (charging),
   // below = orange (discharging), on the axis itself = white.
   const int y0 = mapClip(0, -range, range, GRAPH_HEIGHT, 0);
   int prev_y = -1;
   for (int i = anker_power_hist.first(); i < HISTORY_LEN; i++) {
      const int y    = mapClip(-anker_power_hist.v[i], -range, range, GRAPH_HEIGHT, 0);   // charging (p < 0) plots above zero
      const int from = prev_y < 0 ? y : (y < prev_y ? y : prev_y);
      const int to   = (prev_y < 0 ? y : (y < prev_y ? prev_y : y)) + 1;                  // inclusive, +1 px thickness
      for (int r = from; r <= to; r++) {
         const uint16_t col = r < y0 ? TFT_GREEN : (r > y0 ? TFT_ORANGE : TFT_WHITE);
         vline(i, r, 1, col);
      }
      prev_y = y;
   }

   // Axis labels (drawn last so they stay readable): power on the left, charge level on the right
   for (int k = -2; k <= 2; k += 2) {
      const int y  = mapClip(range * k / 2, -range, range, GRAPH_HEIGHT, 0);
      const int ty = k == 2 ? y + 2 : y - 16;     // keep the text inside the graph
      tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
      snprintf(label, sizeof label, "%+.2fkW", range * k / 2000.0f);       // + = charging
      tft.drawString(label, 2, ty, 2);
      tft.setTextColor(TFT_CYAN, TFT_BLACK, false);
      snprintf(label, sizeof label, "%d%%", (k + 2) * 25);
      tft.drawString(label, SCREEN_W - 40, ty, 2);
   }
   // Key
   tft.setTextColor(TFT_GREEN,  TFT_BLACK, false); tft.drawString("Charge",    60, 3, 2);
   tft.setTextColor(TFT_ORANGE, TFT_BLACK, false); tft.drawString("Discharge", 116, 3, 2);
   tft.setTextColor(TFT_CYAN,   TFT_BLACK, false); tft.drawString("Level",     200, 3, 2);
}

// History of the immersion heater power: one bar per sample, scale 0 to IMMERSION_MAX_POWER_W with
// a grid line at each quarter. Bars use the same colours as the heater icon, so the colour
// bands line up with the grid lines.
static void ImmersionGraph() {
   char label[24];

   for (int k = 0; k <= 4; k++) {
      const int y = mapClip((float)k, 0, 4, GRAPH_HEIGHT, 0);
      tft.drawFastHLine(0, y, SCREEN_W, k == 0 ? TFT_WHITE : TFT_DARKGREY);
   }
   for (int i = 0; i < HISTORY_LEN; i++) {
      if ((HISTORY_LEN - 1 - i) % 60 == 0)
         vline(i, 0, GRAPH_HEIGHT, TFT_DARKGREY);
   }

   for (int i = 0; i < HISTORY_LEN; i++) {
      const float p = immersion_powers[i];
      if (!(p > 10)) continue;                                    // off (also skips NaN)
      const int y = mapClip(p, 0, IMMERSION_MAX_POWER_W, GRAPH_HEIGHT, 0);
      vline(i, y, GRAPH_HEIGHT - y, immersionColour(p));
   }

   // Labels last so they stay readable
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   for (int k = 0; k <= 4; k++) {
      const int y = mapClip((float)k, 0, 4, GRAPH_HEIGHT, 0);
      snprintf(label, sizeof label, "%.2f kW", IMMERSION_MAX_POWER_W * k / 4000.0f);
      tft.drawString(label, 2, k == 4 ? y + 2 : y - 16, 2);
   }
   snprintf(label, sizeof label, "Now %.2f kW", latest_data.immersion_power / 1000.0f);
   tft.drawString(label, 75, 3, 2);
   snprintf(label, sizeof label, "Today %.2f kWh", latest_data.hotwater_kwh);
   tft.drawString(label, 190, 3, 2);
}

// True if a touch is on the immersion heater widget (icon and power / energy text).
static bool touchedImmersion(int x, int y) {
   return x >= IMMERSION_X && x < IMMERSION_X + IMMERSION_W &&
          y >= IMMERSION_Y && y < IMMERSION_Y + IMMERSION_H;
}

// True if a touch is on the battery widget (icon, power/energy text and level bar).
static bool touchedBattery(int x, int y) {
   return x >= BATTERY_X && x < BATTERY_X + BATTERY_W &&
          y >= BATTERY_Y && y < BATTERY_Y + BATTERY_H;
}

// True if a touch is on the Tado room grid.
static bool touchedTado(int x, int y) {
   return x >= TADO_X && x < TADO_X + TADO_W && y >= TADO_Y && y < TADO_Y + TADO_H;
}

// True if a touch is on the outside temperature widget (thermometer and value).
static bool touchedOutside(int x, int y) {
   return x >= OUTSIDE_X && x < OUTSIDE_X + OUTSIDE_W && y >= OUTSIDE_Y && y < OUTSIDE_Y + OUTSIDE_H;
}

// Take one outside temperature sample every OUTSIDE_HIST_INTERVAL_MS.
static void updateOutsideHistory(uint32_t now) {
   static uint32_t last_ms = 0;
   static bool     started = false;
   if (started && (now - last_ms) < OUTSIDE_HIST_INTERVAL_MS) return;
   started = true;
   last_ms = now;

   if (outside_hist_count == OUTSIDE_HIST_SAMPLES)
      memmove(&outside_hist[0], &outside_hist[1], OUTSIDE_HIST_SAMPLES - 1);
   else
      outside_hist_count++;
   outside_hist[outside_hist_count - 1] = isnan(latest_data.outside_temp)
         ? (int8_t)OUTSIDE_NO_DATA : (int8_t)constrain((int)lroundf(latest_data.outside_temp), -100, 100);
}

// Take one Tado history sample every TADO_HIST_INTERVAL_MS.
static void updateTadoHistory(uint32_t now) {
   static uint32_t last_ms = 0;
   static bool     started = false;
   if (started && (now - last_ms) < TADO_HIST_INTERVAL_MS) return;
   started = true;
   last_ms = now;

   if (tado_hist_count == TADO_HIST_SAMPLES)
      memmove(&tado_hist[0], &tado_hist[1], (TADO_HIST_SAMPLES - 1) * sizeof(TadoSample));
   else
      tado_hist_count++;
   TadoSample& s = tado_hist[tado_hist_count - 1];
   s.heating = 0;
   for (int r = 0; r < ROOM_COUNT; r++) {
      s.temp[r] = tado_temp_seen[r] ? (int16_t)lroundf(latest_data.tado_current_temperature[r] * 10.0f) : TADO_NO_DATA;
      const uint32_t level = (uint32_t)constrain((int)lroundf(latest_data.tado_valve[r] * 3.0f / 100.0f), 0, 3);
      s.heating |= level << (2 * r);
   }
}

// Tado history: room temperatures on an auto-ranged scale (multiples of 5 C) over the last 12 hours (newest at the
// right), with one thin strip per room underneath showing its radiator heating level: off = dim dot,
// level 1, 2, 3 = bar 1, 2, 4 px high. The legend (room labels in each room's colour) runs along the top; strips are
// in the same order as the legend, left to right = top to bottom.
static void TadoGraph() {
   static const uint16_t colours[9] = {TFT_RED, TFT_GREEN, TFT_CYAN, TFT_YELLOW, TFT_MAGENTA,
                                       TFT_ORANGE, TFT_WHITE, 0xFE19 /*pink*/, 0x867D /*sky blue*/};
   const int LEGEND_H = 12;                          // legend row along the top
   const int GX       = 26;                          // graph starts here; temperature labels are to the left
   const int GW       = SCREEN_W - GX;               // 294 px = 12 hours
   const int PLOT_Y   = LEGEND_H;                    // temperature plot: 180 px high, 9 px per degree
   const int PLOT_H   = 180;
   const int STRIP_Y  = PLOT_Y + PLOT_H + 3;         // heating strips start here
   const int STRIP_H  = 5;
   const int N        = TADO_HIST_SAMPLES;
   char label[8];

   // Auto range: from the lowest to the highest stored temperature, widened to multiples of
   // TADO_GRAPH_STEP_C (e.g. data 16.4..21.7 C -> scale 15..25 C). At least one step high.
   const float STEP = TADO_GRAPH_STEP_C;
   float t_min = 1e9f, t_max = -1e9f;
   for (int i = 0; i < tado_hist_count; i++) {
      for (int r = 0; r < ROOM_COUNT; r++) {
         if (!ROOMS[r].device || tado_hist[i].temp[r] == TADO_NO_DATA) continue;
         const float t = tado_hist[i].temp[r] / 10.0f;
         if (t < t_min) t_min = t;
         if (t > t_max) t_max = t;
      }
   }
   int scale_lo = TADO_GRAPH_MIN_C, scale_hi = TADO_GRAPH_MAX_C;
   if (t_min <= t_max) {
      scale_lo = (int)(floorf(t_min / STEP) * STEP);
      scale_hi = (int)(ceilf(t_max / STEP) * STEP);
      if (scale_hi <= scale_lo) scale_hi = scale_lo + TADO_GRAPH_STEP_C;
   }

   // x position of sample slot k (0 = oldest slot, N-1 = newest, at the right-hand edge)
   auto slotX = [&](int k) { return GX + (k * (GW - 1)) / (N - 1); };
   auto tempY = [&](float c) { return PLOT_Y + mapClip(c, (float)scale_lo, (float)scale_hi, PLOT_H, 0); };
   auto hoursX = [&](int h) { return GX + GW - 1 - (int)(h * (GW - 1) / 12.0f); };   // x of "h hours ago"

   // Legend, left to right
   int lx = 2;
   tft.setTextDatum(TL_DATUM);
   for (int r = 0; r < ROOM_COUNT; r++) {
      if (!ROOMS[r].device) continue;
      tft.setTextColor(colours[r % 9], TFT_BLACK, false);
      tft.fillRect(lx, 2, 8, 8, colours[r % 9]);
      lx += tft.drawString(ROOMS[r].label, lx + 11, 2, 1) + 12;
   }

   // Grid: horizontal every 5 C, vertical every hour (brighter every 3 hours)
   for (int c = scale_lo; c <= scale_hi; c += TADO_GRAPH_STEP_C)
      tft.drawFastHLine(GX, tempY((float)c), GW, c == scale_lo ? TFT_WHITE : TFT_DARKGREY);
   for (int h = 0; h <= 12; h++)
      vline(hoursX(h), PLOT_Y, PLOT_H + 1, h % 3 == 0 ? TFT_DARKGREY : 0x2104);   // 0x2104: very dark grey

   // Lines and heating strips. The newest sample sits at the right-hand edge.
   const int first_slot = N - tado_hist_count;
   for (int r = 0; r < ROOM_COUNT; r++) {
      if (!ROOMS[r].device) continue;
      const uint16_t col = colours[r % 9];
      const int sy = STRIP_Y + r * STRIP_H;
      int px = -1, py = -1;
      for (int i = 0; i < tado_hist_count; i++) {
         const TadoSample& s = tado_hist[i];
         const int x = slotX(first_slot + i);
         if (s.temp[r] == TADO_NO_DATA) { px = -1; continue; }
         const int y = tempY(s.temp[r] / 10.0f);
         if (px >= 0) tft.drawLine(px, py, x, y, col);
         else         tft.drawPixel(x, y, col);
         const int x_from = i > 0 ? slotX(first_slot + i - 1) + 1 : x;       // bar covers the interval ending at this sample
         static const uint8_t level_h[4] = {0, 1, 2, 4};                       // bar height per heating level
         const int level = (s.heating >> (2 * r)) & 3;
         if (level) tft.fillRect(x_from, sy + (STRIP_H - 1) - level_h[level], x - x_from + 1, level_h[level], col);
         else       tft.drawPixel(x, sy + (STRIP_H - 1) / 2, TFT_DARKGREY);
         px = x; py = y;
      }
   }

   // Axis labels last so they stay readable
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   for (int c = scale_lo; c <= scale_hi; c += TADO_GRAPH_STEP_C) {
      const int y = tempY((float)c);
      snprintf(label, sizeof label, "%dC", c);
      tft.drawString(label, 2, c == scale_hi ? y : (c == scale_lo ? y - 8 : y - 4), 1);
   }
   for (int h = 3; h <= 12; h += 3) {
      snprintf(label, sizeof label, "-%dh", h);
      const int x = hoursX(h);
      tft.drawString(label, h == 12 ? x + 1 : x - 9, PLOT_Y + PLOT_H - 10, 1);
   }
}

// Outside temperature over the last 24 hours (newest at the right), on an auto-ranged scale in multiples
// of OUTSIDE_GRAPH_STEP_C. The line takes the thermometer's colour for each temperature.
static void OutsideGraph() {
   const int GX     = 26;                       // graph starts here; temperature labels are to the left
   const int GW     = SCREEN_W - GX;            // 294 px = 24 hours
   const int PLOT_Y = 16;                       // the heading is above
   const int PLOT_H = 200;                      // hour labels are below
   const int N      = OUTSIDE_HIST_SAMPLES;
   char label[64];

   // Range of the stored temperatures (and of the current one), widened to multiples of the step.
   const int STEP = OUTSIDE_GRAPH_STEP_C;
   int t_min = 1000, t_max = -1000;
   for (int i = 0; i < outside_hist_count; i++) {
      if (outside_hist[i] == OUTSIDE_NO_DATA) continue;
      if (outside_hist[i] < t_min) t_min = outside_hist[i];
      if (outside_hist[i] > t_max) t_max = outside_hist[i];
   }
   if (!isnan(latest_data.outside_temp)) {
      const int now_t = (int)lroundf(latest_data.outside_temp);
      if (now_t < t_min) t_min = now_t;
      if (now_t > t_max) t_max = now_t;
   }
   int scale_lo = 0, scale_hi = 2 * STEP;                      // used while there is no data
   if (t_min <= t_max) {
      scale_lo = (int)floorf((float)t_min / STEP) * STEP;
      scale_hi = (int)ceilf((float)t_max / STEP) * STEP;
      if (scale_hi <= scale_lo) scale_hi = scale_lo + STEP;
   }

   auto slotX = [&](int k) { return GX + (k * (GW - 1)) / (N - 1); };    // 0 = oldest slot, N-1 = newest
   auto tempY = [&](float c) { return PLOT_Y + mapClip(c, (float)scale_lo, (float)scale_hi, PLOT_H, 0); };
   auto hoursX = [&](int h) { return GX + GW - 1 - (int)(h * (GW - 1) / 24.0f); };   // x of "h hours ago"

   // Heading: the current value and the range over the stored period
   tft.setTextDatum(TL_DATUM);
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   if (t_min <= t_max) {
      if (isnan(latest_data.outside_temp))
         snprintf(label, sizeof label, "Outside 24 h:  min %dC  max %dC", t_min, t_max);
      else
         snprintf(label, sizeof label, "Outside 24 h:  now %dC  min %dC  max %dC",
                  (int)lroundf(latest_data.outside_temp), t_min, t_max);
   } else {
      snprintf(label, sizeof label, "Outside 24 h:  no data yet");
   }
   tft.drawString(label, 2, 3, 1);

   // Grid: horizontal at every step, vertical every hour (brighter every 6 hours)
   for (int c = scale_lo; c <= scale_hi; c += STEP)
      tft.drawFastHLine(GX, tempY((float)c), GW, c == scale_lo ? TFT_WHITE : TFT_DARKGREY);
   for (int h = 0; h <= 24; h++)
      vline(hoursX(h), PLOT_Y, PLOT_H + 1, h % 6 == 0 ? TFT_DARKGREY : 0x2104);   // 0x2104: very dark grey

   // Line, two pixels thick, in the thermometer colour of the newer end of each segment
   const int first_slot = N - outside_hist_count;
   int px = -1, py = -1;
   for (int i = 0; i < outside_hist_count; i++) {
      if (outside_hist[i] == OUTSIDE_NO_DATA) { px = -1; continue; }
      const int x = slotX(first_slot + i);
      const int y = tempY((float)outside_hist[i]);
      const uint16_t col = outsideColour((float)outside_hist[i]);
      if (px >= 0) { tft.drawLine(px, py, x, y, col); tft.drawLine(px, py + 1, x, y + 1, col); }
      else           tft.fillRect(x, y, 2, 2, col);
      px = x; py = y;
   }
   if (px >= 0) tft.fillCircle(px, py, 3, TFT_WHITE);          // newest sample

   // Axis labels last so they stay readable
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   for (int c = scale_lo; c <= scale_hi; c += STEP) {
      const int y = tempY((float)c);
      snprintf(label, sizeof label, "%dC", c);
      tft.drawString(label, 2, c == scale_hi ? y : (c == scale_lo ? y - 8 : y - 4), 1);
   }
   for (int h = 6; h <= 24; h += 6) {
      snprintf(label, sizeof label, "-%dh", h);
      const int x = hoursX(h);
      tft.drawString(label, h == 24 ? x + 1 : x - 9, PLOT_Y + PLOT_H + 4, 1);
   }
}

static void drawHM(const char* label, double minutes, int y) {
   tft.drawString(label, 20, y);
   tft.drawNumber((long)(minutes / 60), 170, y);
   tft.drawNumber((long)minutes % 60,   190, y);
}

// Info / debug screen, opened by touching the top strip: one column of lines, INFO_LINE_H pixels apart
// (the 8 pixel high default font, so 6 pixels of space between lines).
#define INFO_TOP_Y   6
#define INFO_LINE_H  14

static void InfoScreen() {
   tft.setTextColor(TFT_WHITE, TFT_BLACK);
   updateSolarTimes();
   chicken_bed_time = isChickenBedTime(solar);
   int y = INFO_TOP_Y;

   tft.drawString(chicken_bed_time ? "CHICKENS BEDTIME" : "CHICKENS UPTIME", 20, y);   y += INFO_LINE_H;

   tft.drawString("IP ", 20, y);
   tft.drawString(WiFi.localIP().toString(), 70, y);                                 y += INFO_LINE_H;

   tft.drawString("Local Time ", 20, y);
   tft.drawNumber(solar.hour,   170, y);
   tft.drawNumber(solar.minute, 190, y);                                             y += INFO_LINE_H;
   {
      time_t now;
      time(&now);
      struct tm gmtimeinfo;
      gmtime_r(&now, &gmtimeinfo);
      tft.drawString("UTC Time ", 20, y);
      tft.drawNumber(gmtimeinfo.tm_hour, 170, y);
      tft.drawNumber(gmtimeinfo.tm_min,  190, y);                                    y += INFO_LINE_H;
   }
   drawHM("Sunrise ", solar.sunrise, y);                                             y += INFO_LINE_H;
   drawHM("Sunset ",  solar.sunset,  y);                                             y += INFO_LINE_H;
   tft.drawString("Chicken After ",          20, y); tft.drawNumber(CHICKEN_AFTER_SUNSET,  170, y);   y += INFO_LINE_H;
   tft.drawString("Chicken Duration ",       20, y); tft.drawNumber(CHICKEN_FLASH_TIME,    170, y);   y += INFO_LINE_H;
   tft.drawString("Display after sunrise",   20, y); tft.drawNumber(DISPLAY_AFTER_SUNRISE, 170, y);   y += INFO_LINE_H;
   tft.drawString("Display After sunset",    20, y); tft.drawNumber(DISPLAY_AFTER_SUNSET,  170, y);   y += INFO_LINE_H;

   // Heat pump diagnostics: Target temp, Current, Voltage, Power mode, Fan speed
   const char* const names[5] = {"T", "C", "V", "P", "F"};
   const int values[5] = {
      (int)latest_data.midea_target_temperature, (int)latest_data.midea_current,
      (int)latest_data.midea_voltage, (int)latest_data.midea_power_mode, (int)latest_data.midea_fan_speed
   };
   for (int k = 0; k < 5; k++) {
      tft.drawString(names[k], 40 * (k + 1) - 10, y);
      tft.drawNumber(values[k], 40 * (k + 1), y);
   }
   y += INFO_LINE_H;

   // Heat pump power now and energy today by activity. "*" marks the category the heat pump is in at the moment.
   const char* const split_names[SPLIT_COUNT] = {"HW  ", "Heat", "Both"};
   for (int k = 0; k < SPLIT_COUNT; k++) {
      char buf[24];
      snprintf(buf, sizeof buf, "%s%c%4.2fkW %4.1fkWh", split_names[k], (ashp_split_active == k) ? '*' : ' ',
               (ashp_split_active == k) ? ashp_split_kw : 0.0f, ashp_split_kwh[k]);
      tft.drawString(buf, 20, y);
      y += INFO_LINE_H;
   }

   tft.drawString(String(OTA_HOSTNAME) + "  " + FW_BUILD, 20, y);
}

/////////////////////////////////////
// Touch
/////////////////////////////////////
static bool readTouch(int& x, int& y) {
   if (!(ts.tirqTouched() && ts.touched())) return false;
   const TS_Point p = ts.getPoint();
   x = constrain(map(p.x, TOUCH_X_MIN, TOUCH_X_MAX, 0, SCREEN_W), 0, SCREEN_W - 1);
   y = constrain(map(p.y, TOUCH_Y_MIN, TOUCH_Y_MAX, 0, SCREEN_H), 0, SCREEN_H - 1);
   LOGF("touch raw=%d,%d,%d screen=%d,%d\n", p.x, p.y, p.z, x, y);
   return true;
}

// Heat pump view, opened by touching the heat pump icon: hot-water buttons (OFF / 40 C / 45 C /
// 50 C / 60 C / Timer) down the left, and a history of the heat pump power on a fixed 0-3 kW scale beside them,
// each bar coloured by what the heat pump was doing (hot water / heating / both).
// Touching the graph closes the view; so does a button (after publishing it).
static void AshpGraph(int graph_x) {
   const float KW_MAX = 3.0f;
   const int   GW     = SCREEN_W - graph_x;    // graph width: the newest GW samples are shown
   char label[16];

   // Grid every 0.5 kW, labelled every 1 kW; vertical line every 60 samples
   for (int k = 0; k <= 6; k++) {
      const float kw = k * 0.5f;
      const int   y  = mapClip(kw, 0, KW_MAX, GRAPH_HEIGHT, 0);
      tft.drawFastHLine(graph_x, y, GW, k == 0 ? TFT_WHITE : TFT_DARKGREY);
   }
   for (int c = 0; c < GW; c++) {
      if ((GW - 1 - c) % 60 == 0)
         vline(graph_x + c, 0, GRAPH_HEIGHT, TFT_DARKGREY);
   }

   // One bar per sample, coloured by what the heat pump was doing (midea/power_mode bits): hot water,
   // heating, both bits set (SPLIT_* order), and grey when neither bit was set.
   const uint16_t colour_hw   = tft.color565(55, 138, 221);    // blue
   const uint16_t colour_heat = TFT_ORANGE;
   const uint16_t colour_both = tft.color565(70, 200, 110);     // green
   const uint16_t colours[SPLIT_COUNT + 1] = {TFT_DARKGREY, colour_hw, colour_heat, colour_both};   // index = ashp_cat_hist
   for (int c = 0; c < GW; c++) {
      const int i = HISTORY_LEN - GW + c;
      if (i < ashp_power_hist.first()) continue;               // not received yet
      const float kw = ashp_power_hist.v[i];
      const int   y  = mapClip(kw, 0, KW_MAX, GRAPH_HEIGHT, 0);
      vline(graph_x + c, y, GRAPH_HEIGHT - y, colours[constrain((int)ashp_cat_hist[i], 0, SPLIT_COUNT)]);
   }

   // Labels last so they stay readable
   tft.setTextColor(TFT_WHITE, TFT_BLACK, false);
   for (int k = 0; k <= 3; k++) {
      const int y = mapClip((float)k, 0, KW_MAX, GRAPH_HEIGHT, 0);
      snprintf(label, sizeof label, "%d kW", k);
      tft.drawString(label, graph_x + 2, k == 3 ? y + 2 : y - 16, 2);
   }
   snprintf(label, sizeof label, "Now %.2f kW", ashpPowerKw());
   tft.drawString(label, graph_x + 60, 3, 2);

   // Key to the bar colours (small text, top right)
   tft.setTextColor(colour_hw,   TFT_BLACK, false); tft.drawString("HW",   graph_x + 165, 6, 1);
   tft.setTextColor(colour_heat, TFT_BLACK, false); tft.drawString("Heat", graph_x + 183, 6, 1);
   tft.setTextColor(colour_both, TFT_BLACK, false); tft.drawString("Both", graph_x + 213, 6, 1);
   tft.setTextColor(TFT_WHITE,   TFT_BLACK, false);
}

static void AshpView() {
   const int GRAPH_X = 70;                      // graph starts here; buttons are in 0..GRAPH_X-1
   const int BOX_X   = 4;
   const int BOX_W   = 62;
   const int BOX_H   = 34;                      // six buttons: 4 + 6 * (34 + 4) = 232 pixels
   const int BOX_GAP = 4;
   // A temperature button publishes midea/set_temperature (the control script then leaves timer mode);
   // Timer publishes midea/mode = timer (retained).
   struct Option { const char* label; const char* payload; float target; bool timer; };
   static const Option options[] = {{"OFF",   "0",     MIDEA_OFF_TARGET_TEMP, false},
                                    {"40 C",  "40",    40, false},
                                    {"45 C",  "45",    45, false},
                                    {"50 C",  "50",    50, false},
                                    {"60 C",  "60",    60, false},
                                    {"Timer", "timer", 0,  true}};
   const int OPTION_COUNT = sizeof options / sizeof options[0];
   auto boxY = [&](int i) { return BOX_GAP + i * (BOX_H + BOX_GAP); };

   tft.fillScreen(TFT_BLACK);
   AshpGraph(GRAPH_X);
   tft.setTextColor(TFT_WHITE, TFT_BLACK);
   for (int i = 0; i < OPTION_COUNT; i++) {
      // In timer mode only the Timer button is highlighted, otherwise the button matching the target
      const bool active = options[i].timer ? latest_data.midea_timer_mode
                        : (!latest_data.midea_timer_mode &&
                           fabsf(latest_data.midea_target_temperature - options[i].target) < 0.5f);
      tft.drawRect(BOX_X, boxY(i), BOX_W, BOX_H, active ? TFT_GREEN : TFT_DARKGREY);
      tft.drawString(options[i].label, BOX_X + 14, boxY(i) + BOX_H / 2 - 8, 2);
   }

   // The touch that opened this view is probably still down: wait for release first so it
   // cannot select an option by itself.
   const uint32_t release_deadline = millis() + 1000;
   while (ts.touched() && (int32_t)(millis() - release_deadline) < 0) delay(10);

   const uint32_t deadline = millis() + ASHP_VIEW_TIMEOUT_MS;
   while ((int32_t)(millis() - deadline) < 0) {
      delay(1);
      client.loop();
#if OTA_ENABLED
      otaLoop();
#endif
#if WEB_MIRROR_ENABLED
      webMirrorLoop();                          // keep the web page updating while this view is open
#endif
      int x, y;
      if (!readTouch(x, y)) continue;
      if (x >= GRAPH_X) return;                 // touch on the graph: close
      for (int i = 0; i < OPTION_COUNT; i++) {
         if (x >= BOX_X && x < BOX_X + BOX_W && y >= boxY(i) && y < boxY(i) + BOX_H) {
            tft.drawRect(BOX_X, boxY(i), BOX_W, BOX_H, TFT_WHITE);
            if (options[i].timer)
               client.publish("midea/mode", options[i].payload, true);    // retained
            else
               client.publish("midea/set_temperature", options[i].payload);
            delay(500);
            return;
         }
      }
   }
}

static void handleTouch(uint32_t now) {
   static bool     touch_active = false;
   static uint32_t last_down    = 0;

   int x = 0, y = 0;
   bool pressed = false;
   if (readTouch(x, y)) {
      last_down = now;
      pressed = !touch_active;      // act once per press, not on every loop pass
      touch_active = true;
   } else if (touch_active && now - last_down > TOUCH_RELEASE_MS) {
      touch_active = false;
   }
   if (!pressed) return;

   setBacklight(BACKLIGHT_FULL);
   tft.fillScreen(TFT_BLACK);
   dashboard_on_screen = false;      // set again below by the branches that draw the dashboard

   if (x > ASHP_X && x < ASHP_X + ASHP_W && y > ASHP_Y && y < ASHP_Y + ASHP_H) {
      AshpView();
      tft.fillScreen(TFT_BLACK);
      drawDashboard();
      dashboard_on_screen = true;
   } else if (touchedImmersion(x, y)) {      // checked first: the battery widget's last 2 rows overlap it
      ImmersionGraph();
   } else if (touchedBattery(x, y)) {
      AnkerGraph();
   } else if (touchedTado(x, y)) {            // before the x < 50 test: the grid extends into that strip
      TadoGraph();
   } else if (touchedOutside(x, y)) {         // before the HotGraph test: that covers x >= 280
      OutsideGraph();
   } else if (y < 50) {
      InfoScreen();
   } else if (x < 50) {
      PowersGraph();
   } else if (x < 280) {
      drawDashboard();
      dashboard_on_screen = true;
   } else {
      HotGraph();
   }
   // Keep what was asked for on screen for a while before the periodic redraw replaces it.
   hold_active = true;
   hold_until  = millis() + TOUCH_HOLD_MS;
   data_dirty  = true;
}

/////////////////////////////////////
// MQTT
/////////////////////////////////////
static void pushPower(float v)     { pushSample(powers, v); }
static void pushImmersion(float v) { pushSample(immersion_powers, v); }
static void pushSolar(float v)     { pushSample(solar_powers, v); }
static void pushTankTop(float v)   { pushSample(previous.top, v); }
static void pushTankUpper(float v) { pushSample(previous.upp, v); }
static void pushTankLower(float v) { pushSample(previous.low, v); }
static void pushTankBottom(float v){ pushSample(previous.bot, v); }
static void pushAnkerPower(float v){ anker_power_hist.push(v); }
static void pushAnkerSoc(float v)  { anker_soc_hist.push(v); }
static void pushAshp(float) {                                    // called after midea_current is stored
   ashp_have_data      = true;
   ashp_last_update_ms = millis();
   ashp_power_hist.push(ashpPowerKw());
   memmove(ashp_cat_hist, ashp_cat_hist + 1, HISTORY_LEN - 1);
   ashp_cat_hist[HISTORY_LEN - 1] = (uint8_t)(ashpSplitCategory() + 1);
}

// Once a second: add the heat pump energy used since the last call, and start a new day at local
// midnight. Power is only counted while midea/current messages keep arriving (so a dropped MQTT
// connection does not keep adding the last value), and only when it is plausible.
static void updateAshpEnergy(uint32_t now) {
   static uint32_t last_tick = 0;
   static uint32_t last_save = 0;
   static float    saved_kwh = -1;
   const uint32_t  dt_ms     = now - last_tick;
   if (dt_ms < 1000) return;
   last_tick = now;

   struct tm t;
   if (!getLocalTime(&t, 0)) return;                              // clock not set yet
   const int day = (t.tm_year + 1900) * 1000 + t.tm_yday;
   if (day != ashp_kwh_day) {                                     // new day (or first run after boot)
      if (ashp_kwh_day != -1) ashp_kwh_today = 0;                 // -1: keep the total loaded from flash
      ashp_kwh_day = day;
      saved_kwh = -1;                                             // force a save below
   }

   const float kw = ashpPowerKw();
   if (ashp_have_data && (now - ashp_last_update_ms) < ASHP_ENERGY_MAX_GAP_MS && kw > 0 && kw < 20) {
      ashp_kwh_today += kw * (float)dt_ms / 3600000.0f;           // kW x ms -> kWh
      data_dirty = true;                                          // let the new total reach the screen
   }

   if (fabsf(ashp_kwh_today - saved_kwh) > 0.001f && (saved_kwh < 0 || now - last_save >= ASHP_ENERGY_SAVE_MS)) {
      last_save = now;
      saved_kwh = ashp_kwh_today;
      prefs.putFloat("ashp_kwh", ashp_kwh_today);
      prefs.putInt("ashp_day", ashp_kwh_day);
   }
}

// Which category the heat pump is in, from the power_mode bits (see ashp_split_kwh). -1 = neither bit set.
static int ashpSplitCategory() {
   const int mode = (int)latest_data.midea_power_mode;
   const bool hw   = (mode & 4) != 0;
   const bool heat = (mode & 2) != 0;
   if (hw && heat) return SPLIT_BOTH;
   if (hw)         return SPLIT_HW;
   if (heat)       return SPLIT_HEAT;
   return -1;
}

// Once a second: add the heat pump energy since the last call to the category it is in (hot water, heating
// or both), and start a new day at local midnight. Same power estimate and safety limits as updateAshpEnergy.
static void updateAshpSplitEnergy(uint32_t now) {
   static uint32_t last_tick = 0;
   static uint32_t last_save = 0;
   static bool     need_save = false;
   static int      saved_day = -1;                                // the day the flash copy belongs to
   const uint32_t  dt_ms     = now - last_tick;
   if (dt_ms < 1000) return;
   last_tick = now;

   struct tm t;
   if (!getLocalTime(&t, 0)) return;                              // clock not set yet
   const int day = (t.tm_year + 1900) * 1000 + t.tm_yday;
   if (day != ashp_split_day) {                                   // new day (or first run after boot)
      if (ashp_split_day != -1)                                   // -1: keep the totals loaded from flash
         for (int k = 0; k < SPLIT_COUNT; k++) ashp_split_kwh[k] = 0;
      ashp_split_day = day;
      need_save = true;
   }

   const float kw  = ashpPowerKw();
   const int   cat = ashpSplitCategory();
   const bool  fresh = ashp_have_data && (now - ashp_last_update_ms) < ASHP_ENERGY_MAX_GAP_MS;
   ashp_split_active = (fresh && cat >= 0) ? cat : -1;
   ashp_split_kw     = (ashp_split_active >= 0 && kw > 0 && kw < 20) ? kw : 0;
   if (ashp_split_kw > 0) {
      ashp_split_kwh[ashp_split_active] += ashp_split_kw * (float)dt_ms / 3600000.0f;   // kW x ms -> kWh
      need_save = true;
   }

   if (need_save && (last_save == 0 || now - last_save >= ASHP_ENERGY_SAVE_MS || ashp_split_day != saved_day)) {
      last_save = now;
      need_save = false;
      prefs.putFloat("split_hw_kwh",   ashp_split_kwh[SPLIT_HW]);
      prefs.putFloat("split_ht_kwh",   ashp_split_kwh[SPLIT_HEAT]);
      prefs.putFloat("split_both_kwh", ashp_split_kwh[SPLIT_BOTH]);
      prefs.putInt("split_day", ashp_split_day);
      saved_day = ashp_split_day;
   }
}

// Once a second: add the net grid energy (import minus export) since the last call, and start a new day
// at local midnight. Counted only while mains power messages keep arriving, so a dropped connection
// does not keep adding the last value, and only when the power is plausible.
static void updateGridEnergy(uint32_t now) {
   static uint32_t last_tick = 0;
   static uint32_t last_save = 0;
   static float    saved_kwh = -1000;
   const uint32_t  dt_ms     = now - last_tick;
   if (dt_ms < 1000) return;
   last_tick = now;

   struct tm t;
   if (!getLocalTime(&t, 0)) return;                              // clock not set yet
   const int day = (t.tm_year + 1900) * 1000 + t.tm_yday;
   if (day != grid_kwh_day) {                                     // new day (or first run after boot)
      if (grid_kwh_day != -1) grid_kwh_today = 0;                 // -1: keep the total loaded from flash
      grid_kwh_day = day;
      saved_kwh = -1000;                                          // force a save below
   }

   const float kw = latest_data.power / 1000.0f;                  // positive = import, negative = export
   if (grid_have_data && (now - grid_last_update_ms) < GRID_ENERGY_MAX_GAP_MS && fabsf(kw) < 30) {
      grid_kwh_today += kw * (float)dt_ms / 3600000.0f;           // kW x ms -> kWh
      data_dirty = true;                                          // let the new total reach the screen
   }

   if (fabsf(grid_kwh_today - saved_kwh) > 0.001f && (saved_kwh < -999 || now - last_save >= GRID_ENERGY_SAVE_MS)) {
      last_save = now;
      saved_kwh = grid_kwh_today;
      prefs.putFloat("grid_kwh", grid_kwh_today);
      prefs.putInt("grid_day", grid_kwh_day);
   }
}

// Once a second: add the solar energy generated since the last call, and start a new day at local
// midnight. Counted only while solaredge messages keep arriving (the publisher sends one every 10 s
// in daylight and nothing when the inverter is asleep) and only when the power is plausible.
static void updateSolarEnergy(uint32_t now) {
   static uint32_t last_tick = 0;
   static uint32_t last_save = 0;
   static float    saved_kwh = -1;
   const uint32_t  dt_ms     = now - last_tick;
   if (dt_ms < 1000) return;
   last_tick = now;

   struct tm t;
   if (!getLocalTime(&t, 0)) return;                              // clock not set yet
   const int day = (t.tm_year + 1900) * 1000 + t.tm_yday;
   if (day != solar_kwh_day) {                                    // new day (or first run after boot)
      if (solar_kwh_day != -1) solar_kwh_today = 0;               // -1: keep the total loaded from flash
      solar_kwh_day = day;
      saved_kwh = -1;                                             // force a save below
   }

   const float kw = latest_data.solaredge_power / 1000.0f;
   if (solar_have_data && (now - solar_last_update_ms) < SOLAR_ENERGY_MAX_GAP_MS && kw > 0 && kw < 20) {
      solar_kwh_today += kw * (float)dt_ms / 3600000.0f;          // kW x ms -> kWh
      data_dirty = true;                                          // let the new total reach the screen
   }

   if (fabsf(solar_kwh_today - saved_kwh) > 0.001f && (saved_kwh < 0 || now - last_save >= SOLAR_ENERGY_SAVE_MS)) {
      last_save = now;
      saved_kwh = solar_kwh_today;
      prefs.putFloat("solar_kwh", solar_kwh_today);
      prefs.putInt("solar_day", solar_kwh_day);
   }
}

static void onPlug1(const uint8_t* data, unsigned int len, float value) {
   latest_data.plug_heater = (int)value;
}
// midea/mode is "timer" or "manual" (retained; published by the Midea control script on the Pi).
static void onMideaMode(const uint8_t* data, unsigned int len, float value) {
   latest_data.midea_timer_mode = (len >= 5 && memcmp(data, "timer", 5) == 0);
}
// midea/t4 is the outside air temperature in whole degrees C. The control script publishes the raw
// 16 bit register, so a temperature below zero arrives as 65536 minus the value: undo that here.
static void onOutsideTemp(const uint8_t* data, unsigned int len, float value) {
   latest_data.outside_temp = (value > 32767.0f) ? value - 65536.0f : value;
}
static void onImmersionPower(const uint8_t* data, unsigned int len, float value) {
   latest_data.immersion_power = value;
   latest_data.immersion_on = value > 0 ? 1 : 0;
   pushImmersion(value);
}
// Read one numeric field out of a JSON payload. Logs and returns false if the payload is not
// valid JSON or the field is missing, so a bad message never overwrites good data with 0.
static bool jsonNumber(const uint8_t* data, unsigned int len, const char* key, const char* who, float& out) {
   JsonDocument doc;
   const DeserializationError err = deserializeJson(doc, reinterpret_cast<const char*>(data), len);
   if (err) {
      Serial.printf("%s: bad JSON (%s)\n", who, err.c_str());
      return false;
   }
   const JsonVariant field = doc[key];
   if (field.isNull()) {
      Serial.printf("%s: no '%s' field\n", who, key);
      return false;
   }
   out = field.as<float>();
   return true;
}

static void onSolarEdge(const uint8_t* data, unsigned int len, float value) {
   float watts;
   if (!jsonNumber(data, len, "watts", "solaredge", watts)) return;
   latest_data.solaredge_power = watts;
   pushSolar(latest_data.solaredge_power);
   solar_have_data      = true;
   solar_last_update_ms = millis();
}

// One grid power reading, from the Anker meter (primary) or the Tasmota monitor (backup). A backup reading is
// ignored while the meter has spoken within GRID_METER_TIMEOUT_MS; a meter reading is always accepted, so the
// meter takes over again on its first good message. Both are in W, positive when importing, negative when
// exporting. Only an accepted reading counts as "heard from the grid", so a bad message never shows as fresh.
static void gridReading(float watts, bool from_meter) {
   const uint32_t now = millis();
   if (from_meter) {
      grid_meter_last_ms = now;
      grid_meter_seen    = true;
   } else if (grid_meter_seen && (now - grid_meter_last_ms) < GRID_METER_TIMEOUT_MS) {
      return;                                          // the meter is available: the backup is not needed
   }
   grid_from_tasmota        = !from_meter;
   latest_data.power        = watts;
   pushPower(watts);
   source_last_ms[SRC_GRID] = now;
   source_seen[SRC_GRID]    = true;
   source_stale[SRC_GRID]   = false;
   grid_have_data           = true;
   grid_last_update_ms      = now;
   LOGF("grid %s %.1f W\n", from_meter ? "anker meter" : "tasmota (backup)", watts);
}

// Anker Smart Meter Gen 2 via anker/smartmeter_mqtt.py: the payload is just the power in W.
static void onMeterPower(const uint8_t* data, unsigned int len, float value) {
   if (!(fabsf(value) < 100000.0f)) return;            // also rejects NaN from a bad payload
   gridReading(value, true);
}

// Tasmota mains energy monitor (backup), e.g.
// {"Time":"...","PowerMonitor": 2807.96 ,"Vrms": 250.27 ,"ApparentPower": 2778.74 }
static void onTasmotaSensor(const uint8_t* data, unsigned int len, float value) {
   float watts;
   if (!jsonNumber(data, len, "PowerMonitor", "tasmota", watts)) return;
   gridReading(watts, false);
}

// One row per subscribed topic. Simple numeric topics just name the field to store into
// (value * scale) and, optionally, a history buffer to append to. Anything more involved
// uses `handler` instead. subscribeAll() and onMessage() both walk this table, so a topic
// can never be handled without being subscribed to (or vice versa).
typedef void (*HistoryFn)(float);
typedef void (*HandlerFn)(const uint8_t*, unsigned int, float);
struct Binding {
   const char* topic;
   float*      target;     // NULL if `handler` is used
   float       scale;
   HistoryFn   history;    // optional
   HandlerFn   handler;    // optional
   int8_t      source;     // Source whose "last heard" time this topic updates, or SRC_NONE
};

static const Binding BINDINGS[] = {
   {"roost/plug1_on",               NULL,                                 1,  NULL,            onPlug1, SRC_NONE},
   {"roost/hot_water_tank_top",     &latest_data.hot_water_tank_top,      1,  pushTankTop,     NULL, SRC_TANK},
   {"roost/hot_water_tank_upper",   &latest_data.hot_water_tank_upper,    1,  pushTankUpper,   NULL, SRC_NONE},
   {"roost/hot_water_tank_lower",   &latest_data.hot_water_tank_lower,    1,  pushTankLower,   NULL, SRC_NONE},
   {"roost/hot_water_tank_bottom",  &latest_data.hot_water_tank_bottom,   1,  pushTankBottom,  NULL, SRC_NONE},
   {"roost/immersion_time",         &latest_data.hotwater_minutes,        60, NULL,            NULL, SRC_NONE},   // hours -> minutes
   {"roost/immersion_energy_today", &latest_data.hotwater_kwh,            1,  NULL,            NULL, SRC_NONE},
   {"roost/immersion_power",        NULL,                                 1,  NULL,            onImmersionPower, SRC_IMMERSION},
   {"anker/battery/curr/battery_power",&latest_data.anker_power,          1,  pushAnkerPower,  NULL, SRC_BATTERY},
   {"anker/battery/curr/battery_soc",  &latest_data.anker_energy,         1,  pushAnkerSoc,    NULL, SRC_NONE},
   {"roost/ashp_power",             &latest_data.ashp_power,              1,  NULL,            NULL, SRC_NONE},
   {"roost/ashp_energy_today",      &latest_data.ashp_energy_today,       1,  NULL,            NULL, SRC_NONE},
   {"midea/current",                &latest_data.midea_current,           1,  pushAshp,        NULL, SRC_ASHP},
   {"midea/voltage",                &latest_data.midea_voltage,           1,  NULL,            NULL, SRC_NONE},
   {"midea/power_mode",             &latest_data.midea_power_mode,        1,  NULL,            NULL, SRC_NONE},
   {"midea/fan_speed",              &latest_data.midea_fan_speed,         1,  NULL,            NULL, SRC_NONE},
   {"midea/target_temperature",     &latest_data.midea_target_temperature,1,  NULL,            NULL, SRC_NONE},
   {"midea/t4",                     NULL,                                 1,  NULL,            onOutsideTemp, SRC_NONE},
   {"midea/mode",                   NULL,                                 1,  NULL,            onMideaMode, SRC_NONE},
   {"solaredge",                    NULL,                                 1,  NULL,            onSolarEdge, SRC_SOLAR},
   {ANKER_METER_PREFIX "total_power", NULL,                               1,  NULL,            onMeterPower,    SRC_NONE},   // grid power, primary
   {TASMOTA_POWER_TOPIC,            NULL,                                 1,  NULL,            onTasmotaSensor, SRC_NONE},   // grid power, backup   // grid power
};
static const int BINDING_COUNT = sizeof(BINDINGS) / sizeof(BINDINGS[0]);

// Tado topics: tado/<device>/current_temperature (e.g. 19.6) and tado/<device>/heating_level
// (0, 1, 2 or 3). The device is looked up in ROOMS; devices not listed are ignored.
static const char TADO_TEMP_FILTER[]  = "tado/+/current_temperature";
static const char TADO_STATE_FILTER[] = "tado/+/heating_level";

static bool handleRoomTopic(const char* topic, const char* text, float value) {
   if (strncmp(topic, "tado/", 5) != 0) return false;
   const char* device = topic + 5;
   const char* slash  = strchr(device, '/');
   if (!slash) return false;
   const size_t dlen  = (size_t)(slash - device);
   const char*  field = slash + 1;
   const bool is_temp  = strcmp(field, "current_temperature") == 0;
   const bool is_state = strcmp(field, "heating_level") == 0;
   if (!is_temp && !is_state) return false;
   if (!(isdigit((unsigned char)text[0]) || text[0] == '-')) return false;   // e.g. "unavailable"

   for (int r = 0; r < ROOM_COUNT; r++) {
      const char* name = ROOMS[r].device;
      if (!name || strlen(name) != dlen || strncmp(name, device, dlen) != 0) continue;
      if (is_temp) {
         latest_data.tado_current_temperature[r] = value;
         tado_temp_seen[r] = true;
         tado_last_ms[r]   = millis();
         tado_stale[r]     = false;
      }
      else         latest_data.tado_valve[r] = constrain((int)value, 0, 3) * 100.0f / 3.0f;
      return true;
   }
   return false;
}

static void onMessage(char* topic, byte* payload, unsigned int length) {
   // Numeric payloads are tiny; copy into a fixed buffer (truncating) instead of building Strings.
   char text[32];
   const size_t n = length < sizeof(text) - 1 ? length : sizeof(text) - 1;
   memcpy(text, payload, n);
   text[n] = '\0';
   const float value = (float)atof(text);
   LOGF("MQTT '%s' '%s'\n", topic, text);

   bool known = handleRoomTopic(topic, text, value);
   for (int i = 0; i < BINDING_COUNT && !known; i++) {
      const Binding& b = BINDINGS[i];
      if (strcmp(topic, b.topic) != 0) continue;
      known = true;
      if (b.source != SRC_NONE) {
         source_last_ms[b.source] = millis();
         source_seen[b.source]    = true;
         source_stale[b.source]   = false;
      }
      if (b.handler) {
         b.handler(payload, length, value);
      } else if (b.target) {
         *b.target = value * b.scale;
         if (b.history) b.history(*b.target);
      }
   }
   if (known) {
      have_data  = true;
      data_dirty = true;   // redrawn from loop(), never from inside the callback
   }
}

// Called from loop(): marks sources (and Tado rooms) that have been silent too long and asks for a
// redraw when one changes state, because a silent source produces no message to trigger it.
// A source never heard since boot counts as silent once the timeout has passed.
static void updateStaleness(uint32_t now) {
   static uint32_t last_check = 0;
   if ((now - last_check) < STALE_CHECK_MS) return;
   last_check = now;

   for (int s = 0; s < SRC_COUNT; s++) {
      const bool stale = (now - (source_seen[s] ? source_last_ms[s] : 0)) > SOURCES[s].timeout_ms;
      if (stale == source_stale[s]) continue;
      source_stale[s] = stale;
      data_dirty = true;
      Serial.printf("%s: %s\n", SOURCES[s].name, stale ? "NO DATA (check sensor)" : "data is back");
   }
   for (int r = 0; r < ROOM_COUNT; r++) {
      if (!ROOMS[r].device) continue;
      const bool stale = (now - (tado_temp_seen[r] ? tado_last_ms[r] : 0)) > STALE_TADO_MS;
      if (stale == tado_stale[r]) continue;
      tado_stale[r] = stale;
      data_dirty = true;
      Serial.printf("tado %s: %s\n", ROOMS[r].label, stale ? "NO DATA (check sensor)" : "data is back");
   }
}

static void subscribeAll() {
   for (int i = 0; i < BINDING_COUNT; i++){
      client.subscribe(BINDINGS[i].topic);
      LOGF("MQTT Subscribe %d '%s' \n", i, BINDINGS[i].topic);
   }
   client.subscribe(TADO_TEMP_FILTER);
   client.subscribe(TADO_STATE_FILTER);
}

/////////////////////////////////////
// Connectivity
/////////////////////////////////////
// Status lines are only shown until the first data arrives, so they never scribble over the dashboard.
static void showStatus(const String& text, int row) {
   Serial.println(text);
   if (have_data) return;
   tft.setTextColor(TFT_WHITE, TFT_BLACK);
   tft.drawString(text + "          ", 0, row * 20, 2);
}

static void connectWifi() {
   showStatus("Connecting to Wifi " + String(WIFI_SSID), 0);
   WiFi.mode(WIFI_STA);
   WiFi.setHostname(OTA_HOSTNAME);
   WiFi.setAutoReconnect(true);
   WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

   const uint32_t start = millis();
   while (WiFi.status() != WL_CONNECTED) {
      if (millis() - start > WIFI_CONNECT_TIMEOUT_MS) {
         showStatus("WiFi failed - restarting", 1);
         delay(2000);
         ESP.restart();
      }
      delay(500);
   }
   Serial.print("IP address: ");
   Serial.println(WiFi.localIP());
   configTzTime(TIME_ZONE_STRING, NTP_SERVER);
}

// Non-blocking (apart from the connect attempt itself): called every loop pass.
static void maintainConnections(uint32_t now) {
   static uint32_t next_try = 0;
   if ((int32_t)(now - next_try) < 0) return;

   if (WiFi.status() != WL_CONNECTED) {
      next_try = now + MQTT_RETRY_MS;
      WiFi.reconnect();
      return;
   }
   if (client.connected()) return;
   showStatus("IP Address: " + WiFi.localIP().toString(), 1);

   next_try = now + MQTT_RETRY_MS;
   showStatus("Connecting to MQTT " + String(mqtt_server), 2);
   // Unique client id from the chip's MAC address.
   const uint64_t mac = ESP.getEfuseMac();
   char mqtt_id[24];
   snprintf(mqtt_id, sizeof mqtt_id, "CYD-%04X%08X", (unsigned)(mac >> 32) & 0xFFFF, (unsigned)mac);
   if (client.connect(mqtt_id)) {
      showStatus("MQTT connected " + String(mqtt_id), 3);
      subscribeAll();
      if (!have_data) showStatus("Waiting for update...", 4);
   } else {
      showStatus("MQTT failed, rc=" + String(client.state()) + " (retrying)", 3);
   }
}

/////////////////////////////////////
// Periodic work
/////////////////////////////////////
// Move the flowing dashes on the house overview arrows. Redraws the house overview ~10 times a
// second, but only while the dashboard is on screen and at least one arrow is carrying power
// (plus one redraw when the last one stops, so the arrows return to their static look).
static void animateArrows(uint32_t now) {
   static uint32_t last_frame = 0;
   static bool     was_flowing = false;
   if (!dashboard_on_screen || (now - last_frame) < ARROW_ANIM_MS) return;
   last_frame = now;
   if (!arrow_flowing && !was_flowing) return;
   was_flowing = arrow_flowing;
   arrow_phase += ARROW_ANIM_STEP_PX;
   drawHouseOverview();                                         // sets arrow_flowing for the next frame
}

// Turn the heat pump icon's fan while midea/fan_speed says it is running: slow, medium or fast
// (FAN_RPM_MEDIUM / FAN_RPM_FAST), stopped below FAN_RPM_MIN or when the heat pump has gone quiet. Redraws
// the heat pump widget ~10 times a second, only while the dashboard is on screen and the fan turns (plus one
// redraw when it stops).
static int fanStepDegrees() {
   if (source_stale[SRC_ASHP]) return 0;
   const float rpm = latest_data.midea_fan_speed;
   if (!(rpm >= FAN_RPM_MIN)) return 0;                             // also false for NaN
   if (rpm >= FAN_RPM_FAST)   return FAN_STEP_FAST_DEG;
   if (rpm >= FAN_RPM_MEDIUM) return FAN_STEP_MEDIUM_DEG;
   return FAN_STEP_SLOW_DEG;
}

static void animateFan(uint32_t now) {
   static uint32_t last_frame   = 0;
   static bool     was_spinning = false;
   if (!dashboard_on_screen || (now - last_frame) < FAN_ANIM_MS) return;
   last_frame = now;
   const int step = fanStepDegrees();
   if (step == 0 && !was_spinning) return;
   was_spinning   = (step != 0);
   ashp_fan_angle = fmodf(ashp_fan_angle + step, 90.0f);
   Ashp_Draw(latest_data.ashp_power, ashp_kwh_today);
}

static void redrawIfDue(uint32_t now) {
   if (!data_dirty) return;
   if (hold_active) {
      if ((int32_t)(now - hold_until) < 0) return;   // a touched screen is still being shown
      hold_active = false;
   }
   if (now - last_redraw < REDRAW_MIN_INTERVAL_MS) return;
   last_redraw = now;
   data_dirty  = false;

   updateSolarTimes();
   chicken_bed_time = isChickenBedTime(solar);
   if (isBacklightTime(solar)) {
      tft.fillScreen(TFT_BLACK);
      setBacklight(BACKLIGHT_FULL);
      drawDashboard();
      dashboard_on_screen = true;
      if (chicken_bed_time)
         tft.drawString("CHICKENS BEDTIME ", 50, 100);
   } else {
      setBacklight(0);
      dashboard_on_screen = false;
   }
}

static void chickenFlash(uint32_t now) {
   static uint32_t last_toggle = 0;
   static bool     bright = true;
   if (!chicken_bed_time || now - last_toggle < CHICKEN_FLASH_PERIOD_MS) return;
   last_toggle = now;
   bright = !bright;
   setBacklight(bright ? BACKLIGHT_FULL : BACKLIGHT_DIM);
}

/////////////////////////////////////
// Arduino entry points
/////////////////////////////////////
static void createSprite(TFT_eSprite& sprite, int w, int h, const char* name) {
   sprite.setColorDepth(8);
   if (sprite.createSprite(w, h) == NULL) {
      Serial.printf("ERROR: could not allocate %s sprite (%dx%d)\n", name, w, h);
      tft.setTextColor(TFT_RED, TFT_BLACK);
      tft.drawString(String("Sprite alloc failed: ") + name, 0, 220, 2);
   }
}

void setup() {
   Serial.begin(115200);
   Serial.printf("Roost version 1.4\n");
   sun.setPosition(LOCAL_LATITUDE, LOCAL_LONGITUDE, LOCAL_STANDARD_UTC_OFFSET);

   tft.init();
   tft.setRotation(1); // landscape

   // Backlight PWM (arduino-esp32 2.x LEDC API; platform is pinned to espressif32@6.5.0)
   ledcSetup(LEDC_CHANNEL_0, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
   ledcAttachPin(LCD_BACK_LIGHT_PIN, LEDC_CHANNEL_0);
   setBacklight(BACKLIGHT_FULL);

   tft.fillScreen(TFT_BLACK);
   createSprite(sprite_power,   POWER_W,   POWER_H,   "power");
   createSprite(sprite_tank,    TANK_W,    TANK_H,    "tank");
   createSprite(sprite_ashp,    ASHP_W,    ASHP_H,    "ashp");
   createSprite(sprite_energy,  ENERGY_W,  ENERGY_H,  "energy");
   createSprite(sprite_tado,    TADO_W,    TADO_H,    "tado");
   createSprite(sprite_battery, BATTERY_W, BATTERY_H, "battery");
   createSprite(sprite_immersion,IMMERSION_W, IMMERSION_H, "immersion");
   createSprite(sprite_outside, OUTSIDE_W, OUTSIDE_H, "outside");

   // Touch screen
   mySpi.begin(XPT2046_CLK, XPT2046_MISO, XPT2046_MOSI, XPT2046_CS);
   ts.begin(mySpi);
   ts.setRotation(1);

   // Blue (cold) .. red (hot) colour scale for the tank
   for (int i = 0; i < WATER_COLOURS; i++) {
      const uint8_t red   = map(i, 0, WATER_COLOURS, 255, 0);
      const uint8_t blue  = map(i, 0, WATER_COLOURS, 0, 255);
      water_temp_colour_scale[i] = tft.color565(red, 0x00, blue);
   }
   // Power / solar / immersion history starts at zero (static storage); tank starts at 20 C.
   for (int i = 0; i < HISTORY_LEN; i++) {
      previous.top[i] = 20;
      previous.upp[i] = 20;
      previous.low[i] = 20;
      previous.bot[i] = 20;
   }

   // Heat pump and solar energy totals for today survive a reboot (see updateAshpEnergy / updateSolarEnergy / updateGridEnergy)
   prefs.begin("roost", false);
   ashp_kwh_today = prefs.getFloat("ashp_kwh", 0);
   ashp_kwh_day   = prefs.getInt("ashp_day", -1);
   solar_kwh_today = prefs.getFloat("solar_kwh", 0);
   solar_kwh_day   = prefs.getInt("solar_day", -1);
   grid_kwh_today  = prefs.getFloat("grid_kwh", 0);
   grid_kwh_day    = prefs.getInt("grid_day", -1);
   ashp_split_kwh[SPLIT_HW]   = prefs.getFloat("split_hw_kwh", 0);
   ashp_split_kwh[SPLIT_HEAT] = prefs.getFloat("split_ht_kwh", 0);
   ashp_split_kwh[SPLIT_BOTH] = prefs.getFloat("split_both_kwh", 0);
   ashp_split_day             = prefs.getInt("split_day", -1);

   connectWifi();
#if OTA_ENABLED
   otaBegin(tft, OTA_HOSTNAME, []() { setBacklight(BACKLIGHT_FULL); });
#endif
#if WEB_MIRROR_ENABLED
   webMirrorBegin(tft);
#endif
   client.setServer(mqtt_server, MQTT_PORT);
   client.setCallback(onMessage);
   client.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);
   if (!client.setBufferSize(MQTT_BUFFER_SIZE))
      Serial.println("ERROR: could not allocate MQTT buffer");
}

void loop() {
   const uint32_t now = millis();
   handleTouch(now);
   chickenFlash(now);
   updateAshpEnergy(now);
   updateGridEnergy(now);
   updateAshpSplitEnergy(now);
   updateSolarEnergy(now);
   updateTadoHistory(now);
   updateOutsideHistory(now);
   updateTankEta(now);
   updateStaleness(now);
   maintainConnections(now);
   client.loop();
#if OTA_ENABLED
   otaLoop();
#endif
#if WEB_MIRROR_ENABLED
   webMirrorLoop();
#endif
   redrawIfDue(millis());
   animateArrows(millis());
   animateFan(millis());
}
