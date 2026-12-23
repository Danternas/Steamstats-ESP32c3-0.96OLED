/*
 * Steam Profile Monitor - ESP32-C3 + 0.96" I2C OLED (SSD1306, 128x64)
 *
 * Polls the Steam Web API and rotates through three configurable pages of
 * profile statistics. Everything is configured from a web page served by the
 * device; settings are stored in LittleFS.
 *
 * Wiring (generic ESP32-C3 board): SDA = GPIO8, SCL = GPIO9. Other pins can be
 * chosen on the settings page. OLED I2C address: 0x3C.
 *
 * Libraries: Adafruit SSD1306, Adafruit GFX, WiFiManager (tzapu),
 * ArduinoJson 7. Tested versions are listed in .github/workflows/build.yml.
 *
 * Board options: Partition Scheme "Huge APP", USB CDC On Boot "Enabled".
 *
 * License: MIT
 */

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <NetworkClientSecure.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <Wire.h>
#include <time.h>
#include <vector>

#define FW_VERSION "0.2.0"  // The release workflow checks this against the tag

/* ================================================================
 * CONSTANTS AND TYPES
 * ================================================================ */

const int SCREEN_WIDTH  = 128;
const int SCREEN_HEIGHT = 64;
const int CHARS_PER_LINE = 21;  // Text size 1
const uint8_t OLED_ADDRESS = 0x3C;

const char CONFIG_PATH[]     = "/config_pages.txt";
const char CONFIG_TMP_PATH[] = "/config_pages.tmp";
const char ADMIN_USER[]      = "admin";

const int MIN_ROTATION_S = 5;
const int MAX_ROTATION_S = 300;

const uint32_t STATUS_INTERVAL_MS  = 60UL * 1000;             // Name, status, age
const uint32_t PROFILE_INTERVAL_MS = 15UL * 60 * 1000;        // Badges, bans, games
const uint32_t SCAN_INTERVAL_MS    = 6UL * 60 * 60 * 1000;    // Achievement rescan
const uint32_t ACHV_PAUSE_MS       = 1000;                    // Between two games
const uint32_t RETRY_MIN_MS        = 30UL * 1000;             // Doubles per failure
const uint32_t RETRY_MAX_MS        = PROFILE_INTERVAL_MS;
const int      ACHV_MAX_TRIES      = 3;                       // Per game

const uint32_t HTTP_TIMEOUT_MS = 5000;
const int HTTP_BAD_BODY = -100;  // Our own code: 200 OK, but unusable content

// GPIOs offered for the display. Left out on the ESP32-C3: 11-17 (flash) and
// 18/19 (USB). Other chips only offer the pins of the selected board.
#if CONFIG_IDF_TARGET_ESP32C3
const int I2C_PINS[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21};
#else
const int I2C_PINS[] = {SDA, SCL};
#endif

enum Stat {
  STAT_USER, STAT_LEVEL, STAT_PLAYTIME, STAT_GAMES, STAT_BADGES,
  STAT_XP, STAT_AGE, STAT_STATUS, STAT_BANS, STAT_ACHIEVEMENTS,
  NUM_STATS
};

struct Config {
  String steamId;
  String apiKey;
  String password;  // Settings page password; empty = no login
  int pageBig[3]    = {STAT_LEVEL, STAT_STATUS, STAT_GAMES};
  int pageSmall1[3] = {STAT_GAMES, STAT_BADGES, STAT_BADGES};
  int pageSmall2[3] = {STAT_AGE, STAT_BANS, STAT_AGE};
  int rotationSeconds = 10;
  int sdaPin = SDA;
  int sclPin = SCL;
};

// A periodic Steam request. Failures are retried with increasing delays.
struct Job {
  const char *name;
  bool (*run)();
  uint32_t interval;
  uint32_t last;
  uint32_t wait;
  int failures;
};

// Reads one HTTP response body, handling Content-Length and chunked transfers.
// Lets responses of any size be parsed without storing them in memory.
class BodyReader {
public:
  BodyReader(Client &client, long contentLength, bool chunked)
    : _client(client), _chunked(chunked),
      _untilClose(!chunked && contentLength < 0),
      _left(chunked || contentLength < 0 ? 0 : contentLength) {}

  // Next body byte, or -1 at the end of the body or on error.
  int read() {
    if (_unread >= 0) {
      int c = _unread;
      _unread = -1;
      return c;
    }
    if (_done || _failed) return -1;
    if (!_untilClose) {
      if (_left == 0 && !(_chunked && nextChunk())) {
        if (!_failed) _done = true;
        return -1;
      }
      _left--;
    }
    return raw();
  }

  size_t readBytes(char *out, size_t length) {
    size_t n = 0;
    int c;
    while (n < length && (c = read()) >= 0) out[n++] = (char)c;
    return n;
  }

  int readNonSpace() {
    int c;
    do c = read(); while (c == ' ' || c == '\t' || c == '\r' || c == '\n');
    return c;
  }

  void unread(int c) { _unread = c; }

  // True once the whole body was received, false if it was cut short.
  bool drain() {
    while (read() >= 0) {}
    return _done;
  }

private:
  int raw() {
    if (_pos == _len) {
      uint32_t start = millis();
      while (_client.available() <= 0) {
        if (!_client.connected()) {
          if (_untilClose) _done = true; else _failed = true;
          return -1;
        }
        if (millis() - start >= HTTP_TIMEOUT_MS) {
          _failed = true;
          return -1;
        }
        delay(1);
      }
      _len = _client.read(_buffer, sizeof(_buffer));
      _pos = 0;
      if (_len <= 0) {
        _len = 0;
        _failed = true;
        return -1;
      }
    }
    return _buffer[_pos++];
  }

  // Reads the next chunk header. False after the last chunk or on error.
  bool nextChunk() {
    int c;
    if (!_firstChunk) {
      while ((c = raw()) != '\n') if (c < 0) return false;
    }
    _firstChunk = false;

    long size = 0;
    int digits = 0;
    bool inSize = true;
    while ((c = raw()) != '\n') {
      if (c < 0) return false;
      if (inSize && isxdigit(c) && digits < 7) {
        size = size * 16 + (isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
        digits++;
      } else {
        inSize = false;
      }
    }
    if (digits == 0) {
      _failed = true;
      return false;
    }
    if (size > 0) {
      _left = size;
      return true;
    }
    // Last chunk: skip trailers up to and including the empty line
    int lineLength = 0;
    while ((c = raw()) >= 0) {
      if (c == '\n') {
        if (lineLength == 0) return false;
        lineLength = 0;
      } else if (c != '\r') {
        lineLength++;
      }
    }
    return false;
  }

  Client &_client;
  bool _chunked;
  bool _untilClose;
  long _left;
  bool _firstChunk = true;
  bool _done = false;
  bool _failed = false;
  int _unread = -1;
  uint8_t _buffer[256];
  int _len = 0;
  int _pos = 0;
};

/* ================================================================
 * STATE
 * ================================================================ */

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
WebServer server(80);
NetworkClientSecure steamClient;  // Kept open between requests
HTTPClient http;

Config config;

const char *const statLabels[NUM_STATS] = {
  "User", "Level", "Playtime", "Games", "Badges",
  "XP Total", "Acct Age", "Status", "Bans", "Achvs"
};
String statValues[NUM_STATS];

bool needDisplayUpdate = true;
int currentPage = 0;
uint32_t lastPageSwitch = 0;

// Achievement scan: one request per game, totals published when it completes
std::vector<uint32_t> scanAppIds;
size_t scanPosition = 0;
bool scanActive = false;
bool scanEverDone = false;     // Has a total been shown yet?
bool scanSkippedGames = false; // Some games kept failing; total is approximate
bool scanSawPrivate = false;
int scanTries = 0;             // Failed attempts for the current game
int scanFailures = 0;          // Consecutive failures, for the retry delay
uint32_t scanUnlocked = 0;
uint32_t scanTotal = 0;
uint32_t lastScanStart = 0;
uint32_t lastAchvRequest = 0;
uint32_t achvWait = 0;

/* ================================================================
 * HELPERS
 * ================================================================ */

// Updates a stat and schedules a redraw if it changed.
void setStat(int index, const String &value) {
  if (statValues[index] == value) return;
  statValues[index] = value;
  needDisplayUpdate = true;
}

// Strict integer parsing: digits only, within [low, high].
bool parseNumber(const String &text, int low, int high, int &out) {
  if (text.length() == 0 || text.length() > 6) return false;
  for (size_t i = 0; i < text.length(); i++) {
    if (!isdigit((unsigned char)text[i])) return false;
  }
  long value = text.toInt();
  if (value < low || value > high) return false;
  out = (int)value;
  return true;
}

bool isI2cPin(int pin) {
  for (int candidate : I2C_PINS) {
    if (candidate == pin) return true;
  }
  return false;
}

bool isAlphanumeric(const String &text) {
  for (size_t i = 0; i < text.length(); i++) {
    if (!isalnum((unsigned char)text[i])) return false;
  }
  return true;
}

String htmlEscape(const String &text) {
  String out;
  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += c;
    }
  }
  return out;
}

// The OLED font only covers ASCII: show one '?' per other character.
String toDisplayText(const String &utf8) {
  String out;
  for (size_t i = 0; i < utf8.length(); i++) {
    uint8_t c = (uint8_t)utf8[i];
    if (c >= 0x20 && c < 0x7F) out += (char)c;
    else if ((c & 0xC0) != 0x80) out += '?';  // Skip UTF-8 continuation bytes
  }
  return out;
}

String fitText(const String &text, size_t maxChars) {
  if (text.length() <= maxChars) return text;
  return text.substring(0, maxChars - 2) + "..";
}

uint32_t retryDelay(int failures) {
  uint32_t wait = RETRY_MIN_MS;
  while (--failures > 0 && wait < RETRY_MAX_MS) wait *= 2;
  return wait < RETRY_MAX_MS ? wait : RETRY_MAX_MS;
}

/* ================================================================
 * DISPLAY
 * ================================================================ */

void drawHotspotInfo(const String &ssid) {
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("== HOTSPOT ACTIVE ==");
  display.drawFastHLine(0, 10, SCREEN_WIDTH, SSD1306_WHITE);
  display.setCursor(0, 16);
  display.print("SSID: " + ssid);
  display.setCursor(0, 28);
  display.print("IP:   192.168.4.1");
  display.setCursor(0, 44);
  display.print("Connect to WiFi");
  display.setCursor(0, 54);
  display.print("to setup device.");
  display.display();
}

void configModeCallback(WiFiManager *manager) {
  Serial.println("[WIFI] Setup hotspot started: " + manager->getConfigPortalSSID());
  drawHotspotInfo(manager->getConfigPortalSSID());
}

void drawSetupPrompt() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("  == NEED SETUP ==");
  display.drawFastHLine(0, 12, SCREEN_WIDTH, SSD1306_WHITE);
  display.setCursor(0, 24);
  display.print("Open browser to:");
  display.setCursor(0, 36);
  display.print("http://" + WiFi.localIP().toString());
  display.display();
}

void drawSmallStat(int y, int stat) {
  display.setCursor(0, y);
  display.print(fitText(String(statLabels[stat]) + ": " + toDisplayText(statValues[stat]),
                        CHARS_PER_LINE));
}

void drawStats(bool isConnected) {
  display.clearDisplay();
  display.setTextSize(1);

  // Header: centered user name (6 px per character)
  String user = fitText(toDisplayText(statValues[STAT_USER]), 14);
  display.setCursor((SCREEN_WIDTH - 6 * (int)user.length()) / 2, 0);
  display.print(user);

  // Top right: slow spinner when connected, blinking dot when not
  if (!isConnected) {
    if ((millis() / 500) % 2 == 0) display.fillRect(124, 2, 2, 2, SSD1306_WHITE);
  } else {
    switch ((millis() / 10000) % 4) {
      case 0: display.drawFastVLine(124, 0, 6, SSD1306_WHITE); break;
      case 1: display.drawLine(122, 5, 127, 0, SSD1306_WHITE); break;
      case 2: display.drawFastHLine(122, 2, 6, SSD1306_WHITE); break;
      case 3: display.drawLine(122, 0, 127, 5, SSD1306_WHITE); break;
    }
  }
  display.drawFastHLine(0, 9, SCREEN_WIDTH, SSD1306_WHITE);

  int big = config.pageBig[currentPage];
  display.setCursor(0, 14);
  display.print(String(statLabels[big]) + ":");
  display.setTextSize(2);
  display.setCursor(0, 24);
  display.print(fitText(toDisplayText(statValues[big]), 10));

  display.setTextSize(1);
  drawSmallStat(44, config.pageSmall1[currentPage]);
  drawSmallStat(54, config.pageSmall2[currentPage]);
  display.display();
}

/* ================================================================
 * SETTINGS STORAGE
 * ================================================================
 * One value per line: Steam ID, API key, then for each of the three pages
 * its big, first small and second small stat, then the rotation time.
 * Since 0.2.0 also: SDA pin, SCL pin, settings password.
 */

String readConfigLine(File &file) {
  if (!file.available()) return "";
  String line = file.readStringUntil('\n');
  line.trim();
  return line;
}

// Invalid or missing values keep their defaults.
void loadConfig() {
  if (!LittleFS.begin(true)) {  // true = format if it cannot be mounted
    Serial.println("[FS] Failed to mount LittleFS");
    return;
  }
  if (!LittleFS.exists(CONFIG_PATH)) {
    Serial.println("[FS] No saved settings, using defaults");
    return;
  }
  File file = LittleFS.open(CONFIG_PATH, "r");
  if (!file) return;

  config.steamId = readConfigLine(file);
  config.apiKey  = readConfigLine(file);
  for (int i = 0; i < 3; i++) {
    parseNumber(readConfigLine(file), 0, NUM_STATS - 1, config.pageBig[i]);
    parseNumber(readConfigLine(file), 0, NUM_STATS - 1, config.pageSmall1[i]);
    parseNumber(readConfigLine(file), 0, NUM_STATS - 1, config.pageSmall2[i]);
  }
  parseNumber(readConfigLine(file), MIN_ROTATION_S, MAX_ROTATION_S, config.rotationSeconds);

  int sda, scl;
  if (parseNumber(readConfigLine(file), 0, 99, sda) &&
      parseNumber(readConfigLine(file), 0, 99, scl) &&
      isI2cPin(sda) && isI2cPin(scl) && sda != scl) {
    config.sdaPin = sda;
    config.sclPin = scl;
  }
  config.password = readConfigLine(file);
  file.close();
  Serial.println("[FS] Settings loaded");
}

// Writes a temporary file first, so a power cut cannot lose the old settings.
bool saveConfig(const Config &c) {
  File file = LittleFS.open(CONFIG_TMP_PATH, "w");
  if (!file) return false;

  String text = c.steamId + "\n" + c.apiKey + "\n";
  for (int i = 0; i < 3; i++) {
    text += String(c.pageBig[i]) + "\n" + String(c.pageSmall1[i]) + "\n" +
            String(c.pageSmall2[i]) + "\n";
  }
  text += String(c.rotationSeconds) + "\n" + String(c.sdaPin) + "\n" +
          String(c.sclPin) + "\n" + c.password + "\n";

  bool written = file.print(text) == text.length();
  file.close();
  return written && LittleFS.rename(CONFIG_TMP_PATH, CONFIG_PATH);
}

/* ================================================================
 * STEAM API
 * ================================================================ */

// Skips ahead to just after `"key":`. False if the body ends first.
bool skipToKey(BodyReader &body, const char *key) {
  String pattern = "\"" + String(key) + "\"";
  size_t matched = 0;
  int c;
  while ((c = body.read()) >= 0) {
    if (c == pattern[matched]) {
      if (++matched < pattern.length()) continue;
      c = body.readNonSpace();
      if (c == ':') return true;
      if (c < 0) return false;
    }
    matched = (c == '"') ? 1 : 0;
  }
  return false;
}

// Calls handle(object) for each object of the array that follows, holding only
// one in memory at a time. False if the array is malformed or cut short.
template <typename Handler>
bool forEachObject(BodyReader &body, Handler handle) {
  if (body.readNonSpace() != '[') return false;
  int c = body.readNonSpace();
  if (c == ']') return true;
  body.unread(c);

  JsonDocument item;
  while (true) {
    if (deserializeJson(item, body)) return false;
    handle(item);
    c = body.readNonSpace();
    if (c == ']') return true;
    if (c != ',') return false;
  }
}

// GET https://api.steampowered.com/<path>&key=... On 200, parse(body) runs.
// Returns the HTTP status, a negative HTTPClient error, or HTTP_BAD_BODY.
template <typename Parser>
int steamGet(const String &path, Parser parse) {
  String url = "https://api.steampowered.com/" + path + "&key=" + config.apiKey;

  int code = 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    bool reused = steamClient.connected();
    http.begin(steamClient, url);
    code = http.GET();
    if (code > 0 || !reused) break;
    // Steam may have closed the idle connection: try once on a new one
    http.end();
    steamClient.stop();
  }

  bool reusable = false;
  if (code == 200) {
    String encoding = http.header("Transfer-Encoding");
    BodyReader body(steamClient, http.getSize(), encoding.equalsIgnoreCase("chunked"));
    if (!parse(body)) code = HTTP_BAD_BODY;
    else reusable = body.drain();
  }
  http.end();
  if (!reusable) steamClient.stop();
  return code;
}

bool logResult(const char *what, int code) {
  if (code == 200) return true;
  if (code == 401 || code == 403)
    Serial.printf("[STEAM] %s refused (HTTP %d) - check the API key\n", what, code);
  else
    Serial.printf("[STEAM] %s failed (%d)\n", what, code);
  return false;
}

// Name, online status and account age
bool fetchSummary() {
  return logResult("Summary", steamGet(
    "ISteamUser/GetPlayerSummaries/v2/?steamids=" + config.steamId,
    [](BodyReader &body) {
      JsonDocument doc;
      if (deserializeJson(doc, body)) return false;
      JsonVariant players = doc["response"]["players"];
      if (!players.is<JsonArray>()) return false;
      JsonObject player = players[0];
      if (player.isNull()) {
        setStat(STAT_USER, "Unknown ID");
        return true;
      }
      setStat(STAT_USER, player["personaname"] | "?");

      if (player["timecreated"].isNull()) {
        setStat(STAT_AGE, "Private");
      } else {
        int64_t age = (int64_t)time(nullptr) - player["timecreated"].as<int64_t>();
        const int64_t DAY = 86400, YEAR = 31556952;  // Average year, leap days included
        if (time(nullptr) < 1000000 || age < 0) setStat(STAT_AGE, "NTP Err");
        else setStat(STAT_AGE, String((long)(age / YEAR)) + "y " +
                               String((long)(age % YEAR / DAY)) + "d");
      }

      if (player["gameextrainfo"].is<const char *>()) {
        setStat(STAT_STATUS, player["gameextrainfo"].as<const char *>());
      } else {
        switch (player["personastate"] | 0) {
          case 0:  setStat(STAT_STATUS, "Offline"); break;
          case 2:  setStat(STAT_STATUS, "Busy");    break;
          case 3:  setStat(STAT_STATUS, "Away");    break;
          case 4:  setStat(STAT_STATUS, "Snooze");  break;
          default: setStat(STAT_STATUS, "Online");  break;
        }
      }
      return true;
    }));
}

// Level, XP and badge count
bool fetchBadges() {
  return logResult("Badges", steamGet(
    "IPlayerService/GetBadges/v1/?steamid=" + config.steamId,
    [](BodyReader &body) {
      JsonDocument filter;
      filter["response"]["player_level"] = true;
      filter["response"]["player_xp"] = true;
      filter["response"]["badges"][0]["badgeid"] = true;
      JsonDocument doc;
      if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return false;
      JsonObject response = doc["response"];
      if (response.isNull()) return false;
      if (response["player_level"].isNull()) {
        setStat(STAT_LEVEL, "Private");
        setStat(STAT_XP, "Private");
        setStat(STAT_BADGES, "Private");
      } else {
        setStat(STAT_LEVEL, String(response["player_level"].as<long>()));
        setStat(STAT_XP, String(response["player_xp"].as<long>()));
        setStat(STAT_BADGES, String((unsigned long)response["badges"].size()));
      }
      return true;
    }));
}

bool fetchBans() {
  return logResult("Bans", steamGet(
    "ISteamUser/GetPlayerBans/v1/?steamids=" + config.steamId,
    [](BodyReader &body) {
      JsonDocument doc;
      if (deserializeJson(doc, body)) return false;
      if (!doc["players"].is<JsonArray>()) return false;
      JsonObject player = doc["players"][0];
      if (player.isNull()) return true;  // Unknown ID, reported by the summary
      bool banned = player["VACBanned"].as<bool>() || player["CommunityBanned"].as<bool>();
      setStat(STAT_BANS, banned ? "Flagged" : "Clean");
      return true;
    }));
}

void showScanResult() {
  String text = String((unsigned long)scanUnlocked) + "/" + String((unsigned long)scanTotal);
  if (scanTotal == 0 && scanSawPrivate) text = "Private";
  else if (scanSkippedGames) text = "~" + text;
  setStat(STAT_ACHIEVEMENTS, text);
  scanEverDone = true;
  scanActive = false;
  std::vector<uint32_t>().swap(scanAppIds);  // Free the memory
  Serial.println("[ACHV] Scan complete: " + text);
}

void startScan(std::vector<uint32_t> &appIds) {
  scanAppIds.swap(appIds);
  scanPosition = 0;
  scanUnlocked = scanTotal = 0;
  scanTries = scanFailures = 0;
  scanSkippedGames = scanSawPrivate = false;
  scanActive = true;
  lastScanStart = millis();
  achvWait = 0;
  Serial.printf("[ACHV] Scanning %u games\n", (unsigned)scanAppIds.size());
  if (scanAppIds.empty()) showScanResult();
}

// Game count and playtime. Also starts an achievement scan when one is due.
bool fetchGames() {
  bool scanDue = !scanActive && (!scanEverDone || millis() - lastScanStart >= SCAN_INTERVAL_MS);
  std::vector<uint32_t> appIds;
  uint32_t games = 0, minutes = 0;
  bool isPrivate = false;

  int code = steamGet(
    "IPlayerService/GetOwnedGames/v1/?include_played_free_games=1&steamid=" + config.steamId,
    [&](BodyReader &body) {
      // Private libraries give an empty response, empty ones only a count
      if (!skipToKey(body, "game_count")) {
        isPrivate = true;
        return body.drain();
      }
      if (!skipToKey(body, "games")) return body.drain();
      return forEachObject(body, [&](JsonDocument &game) {
        games++;
        minutes += game["playtime_forever"].as<uint32_t>();
        if (scanDue) appIds.push_back(game["appid"].as<uint32_t>());
      });
    });
  if (!logResult("Games", code)) return false;

  if (isPrivate) {
    setStat(STAT_GAMES, "Private");
    setStat(STAT_PLAYTIME, "Private");
    if (!scanActive) setStat(STAT_ACHIEVEMENTS, "Private");
    return true;
  }
  setStat(STAT_GAMES, String((unsigned long)games));
  setStat(STAT_PLAYTIME, String((unsigned long)(minutes / 1440)) + "d " +
                         String((unsigned long)(minutes % 1440 / 60)) + "h");
  if (scanDue) startScan(appIds);
  return true;
}

// Fetches the achievements of one game.
void scanNextGame() {
  uint32_t unlocked = 0, total = 0;
  int code = steamGet(
    "ISteamUserStats/GetPlayerAchievements/v1/?steamid=" + config.steamId +
      "&appid=" + String((unsigned long)scanAppIds[scanPosition]),
    [&](BodyReader &body) {
      if (!skipToKey(body, "achievements")) return body.drain();  // Game has none
      return forEachObject(body, [&](JsonDocument &achievement) {
        total++;
        if (achievement["achieved"].as<int>() != 0) unlocked++;
      });
    });
  lastAchvRequest = millis();

  // 400, 403 and 404 are final answers: no achievements, or not public
  bool connectionProblem = (code <= 0 && code != HTTP_BAD_BODY) || code == 401 || code == 429;
  bool gameProblem = code == HTTP_BAD_BODY || code >= 500;
  if (connectionProblem || (gameProblem && ++scanTries < ACHV_MAX_TRIES)) {
    achvWait = retryDelay(++scanFailures);
    logResult("Achievements", code);
    return;
  }

  if (code == 200) {
    scanUnlocked += unlocked;
    scanTotal += total;
  } else if (gameProblem) {
    scanSkippedGames = true;
    Serial.printf("[ACHV] Skipped app %lu (%d)\n",
                  (unsigned long)scanAppIds[scanPosition], code);
  } else if (code == 403) {
    scanSawPrivate = true;
  }
  scanTries = scanFailures = 0;
  achvWait = ACHV_PAUSE_MS;

  if (++scanPosition >= scanAppIds.size()) {
    showScanResult();
  } else if (!scanEverDone) {
    setStat(STAT_ACHIEVEMENTS, String((int)(scanPosition * 100 / scanAppIds.size())) + "%");
  }
}

Job jobs[] = {
  {"summary", fetchSummary, STATUS_INTERVAL_MS,  0, 0, 0},
  {"badges",  fetchBadges,  PROFILE_INTERVAL_MS, 0, 0, 0},
  {"bans",    fetchBans,    PROFILE_INTERVAL_MS, 0, 0, 0},
  {"games",   fetchGames,   PROFILE_INTERVAL_MS, 0, 0, 0},
};

// Makes at most one request per call, so the settings page stays responsive.
void pollSteam() {
  for (Job &job : jobs) {
    if (millis() - job.last < job.wait) continue;
    bool ok = job.run();
    job.failures = ok ? 0 : job.failures + 1;
    job.wait = ok ? job.interval : retryDelay(job.failures);
    job.last = millis();
    return;
  }
  if (scanActive && millis() - lastAchvRequest >= achvWait) scanNextGame();
}

// Forgets all fetched data, at startup and when the account changes.
void resetStats() {
  for (String &value : statValues) value = "-";
  statValues[STAT_USER] = "Loading...";
  scanActive = scanEverDone = false;
  for (Job &job : jobs) job.wait = job.failures = 0;
  needDisplayUpdate = true;
}

/* ================================================================
 * SETTINGS PAGE
 * ================================================================ */

const char PAGE_HEAD[] = R"rawliteral(<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width, initial-scale=1'><title>Steam Monitor</title><style>
body{font-family:sans-serif;background:#1b2838;color:#c7d5e0;padding:20px;}
.card{background:#171a21;padding:20px;border-radius:5px;max-width:450px;margin:auto;box-shadow:0 4px 8px rgba(0,0,0,0.3);}
h2,h3{color:#66c0f4;margin-top:0;}
input:not([type=checkbox]):not([type=submit]),select{width:100%;padding:8px;box-sizing:border-box;background:#2a475e;color:#fff;border:1px solid #1b2838;border-radius:3px;margin-bottom:5px;}
.btn{background:#5c7e10;color:#fff;border:0;padding:10px 15px;cursor:pointer;border-radius:3px;width:100%;font-weight:bold;margin-top:15px;}
.btn:hover{background:#7a9c1e;}
.btn-warn{background:#a32a2a;}
.btn-warn:hover{background:#c43b3b;}
hr{border:0;border-top:1px solid #2a475e;margin:20px 0;}
.row{margin-bottom:12px;}
.pg-box{background:#202530;padding:12px;border-radius:4px;margin-bottom:15px;border-left:4px solid #66c0f4;}
a,small{font-size:0.8em;color:#66c0f4;}
</style></head><body><div class='card'>)rawliteral";

const char PAGE_FOOT[] = "</div></body></html>";

void sendMessage(int code, const String &title, const String &detail, bool goBack) {
  String html = PAGE_HEAD;
  html += "<h2>" + title + "</h2><p>" + detail + "</p><a href='/'>Back to settings</a>";
  if (goBack) html += "<script>setTimeout(function(){location.href='/';},1500);</script>";
  html += PAGE_FOOT;
  server.send(code, "text/html", html);
}

// Sends a login prompt and returns false if a password is set and missing.
bool requireLogin() {
  if (config.password.length() == 0) return true;
  if (server.authenticate(ADMIN_USER, config.password.c_str())) return true;
  server.requestAuthentication();
  return false;
}

// Browsers say which site a form was sent from. Rejects other websites
// trying to change settings through the visitor's browser.
bool requireSameSite() {
  String source = server.header("Origin");
  if (source.length() == 0) source = server.header("Referer");
  if (source.length() == 0) return true;  // Not sent by a browser form

  int start = source.indexOf("://");
  if (start >= 0) {
    source = source.substring(start + 3);
    int slash = source.indexOf('/');
    if (slash >= 0) source = source.substring(0, slash);
    if (source.equalsIgnoreCase(server.hostHeader())) return true;
  }
  sendMessage(403, "Request blocked", "It came from another website.", false);
  return false;
}

String statSelect(const String &name, int selected) {
  String html = "<select name='" + name + "'>";
  for (int i = 0; i < NUM_STATS; i++) {
    html += "<option value='" + String(i) + "'" + (i == selected ? " selected>" : ">") +
            statLabels[i] + "</option>";
  }
  return html + "</select>";
}

String pinSelect(const String &name, int selected) {
  String html = "<select name='" + name + "'>";
  for (int pin : I2C_PINS) {
    html += "<option value='" + String(pin) + "'" + (pin == selected ? " selected>" : ">") +
            "GPIO" + String(pin) + "</option>";
  }
  return html + "</select>";
}

void handleRoot() {
  if (!requireLogin()) return;

  String html;
  html.reserve(9000);
  html = PAGE_HEAD;
  html += "<h2>Steam Monitor Setup</h2><form action='/save' method='POST' autocomplete='off'>";

  html += "<div class='row'><label><b>Steam ID64:</b><br>"
          "<input type='text' name='steam_id' maxlength='20' placeholder='e.g., 7656119...' value='";
  html += htmlEscape(config.steamId);
  html += "'></label><a href='https://steamid.io/' target='_blank' rel='noreferrer'>Find your SteamID64 number &rarr;</a></div>";

  html += "<div class='row'><label><b>Steam Web API Key:</b><br>"
          "<input type='password' name='api_token' maxlength='63' autocomplete='new-password' placeholder='";
  html += config.apiKey.length() ? "Saved - leave blank to keep it" : "Enter your Steam API key";
  html += "'></label><a href='https://steamcommunity.com/dev/apikey' target='_blank' rel='noreferrer'>Get Steam API Key &rarr;</a></div><hr>";

  html += "<div class='row'><label><b>Page Rotation Speed (Seconds):</b><br><input type='number' name='rot_speed' min='" +
          String(MIN_ROTATION_S) + "' max='" + String(MAX_ROTATION_S) + "' value='" +
          String(config.rotationSeconds) + "'></label></div><hr>";

  for (int i = 0; i < 3; i++) {
    String prefix = "p" + String(i);
    html += "<div class='pg-box'><h3>Page " + String(i + 1) + " Layout</h3>";
    html += "<div class='row'><label>Main Highlight Stat (Big Size):<br>" +
            statSelect(prefix + "_big", config.pageBig[i]) + "</label></div>";
    html += "<div class='row'><label>Sub Stat Slot 1 (Small):<br>" +
            statSelect(prefix + "_s1", config.pageSmall1[i]) + "</label></div>";
    html += "<div class='row'><label>Sub Stat Slot 2 (Small):<br>" +
            statSelect(prefix + "_s2", config.pageSmall2[i]) + "</label></div></div>";
  }

  html += "<div class='pg-box'><h3>Display Pins</h3><div class='row'><label>SDA:<br>" +
          pinSelect("sda", config.sdaPin) + "</label></div><div class='row'><label>SCL:<br>" +
          pinSelect("scl", config.sclPin) + "</label></div>"
          "<small>Changing pins restarts the device. If the screen stays blank, "
          "come back to this page and change them again.</small></div>";

  html += "<div class='pg-box'><h3>Page Password</h3><div class='row'>"
          "<input type='password' name='password' maxlength='32' autocomplete='new-password' placeholder='";
  html += config.password.length() ? "Set - leave blank to keep it" : "Optional";
  html += "'></div>";
  if (config.password.length())
    html += "<div class='row'><label><input type='checkbox' name='no_password' value='1'> Remove password</label></div>";
  html += "<small>Log in with the user name <b>admin</b>. If you forget the password, "
          "the device has to be erased and set up again.</small></div>";

  html += "<input type='submit' value='Save All Settings' class='btn'></form><hr>"
          "<form action='/reset_wifi' method='POST' onsubmit=\"return confirm('Reset Wi-Fi?');\">"
          "<input type='submit' value='Reset Wi-Fi Settings' class='btn btn-warn'></form>"
          "<p><small>Firmware " FW_VERSION "</small></p>";
  html += PAGE_FOOT;
  server.send(200, "text/html", html);
}

// Reads a number from the form. A missing field keeps the current value.
bool readNumberArg(const String &name, int low, int high, int &out) {
  if (!server.hasArg(name)) return true;
  return parseNumber(server.arg(name), low, high, out);
}

// Applies the submitted form to `c`. Returns an error message, or "" if valid.
String readSettingsForm(Config &c) {
  if (server.hasArg("steam_id")) {
    c.steamId = server.arg("steam_id");
    c.steamId.trim();
    if (c.steamId.length() > 20 || !isAlphanumeric(c.steamId))
      return "The Steam ID64 may only contain digits.";
    for (size_t i = 0; i < c.steamId.length(); i++) {
      if (!isdigit((unsigned char)c.steamId[i])) return "The Steam ID64 may only contain digits.";
    }
  }

  String key = server.arg("api_token");
  key.trim();
  if (key.length() > 63 || !isAlphanumeric(key))
    return "The API key may only contain letters and digits.";
  if (key.length()) c.apiKey = key;

  if (!readNumberArg("rot_speed", MIN_ROTATION_S, MAX_ROTATION_S, c.rotationSeconds))
    return "The rotation speed must be " + String(MIN_ROTATION_S) + " to " +
           String(MAX_ROTATION_S) + " seconds.";

  for (int i = 0; i < 3; i++) {
    String prefix = "p" + String(i);
    if (!readNumberArg(prefix + "_big", 0, NUM_STATS - 1, c.pageBig[i]) ||
        !readNumberArg(prefix + "_s1", 0, NUM_STATS - 1, c.pageSmall1[i]) ||
        !readNumberArg(prefix + "_s2", 0, NUM_STATS - 1, c.pageSmall2[i]))
      return "Unknown stat in the page layout.";
  }

  if (!readNumberArg("sda", 0, 99, c.sdaPin) || !readNumberArg("scl", 0, 99, c.sclPin) ||
      !isI2cPin(c.sdaPin) || !isI2cPin(c.sclPin))
    return "That display pin cannot be used.";
  if (c.sdaPin == c.sclPin) return "SDA and SCL must be different pins.";

  String password = server.arg("password");
  password.trim();
  if (password.length() > 32) return "The password can be at most 32 characters.";
  for (size_t i = 0; i < password.length(); i++) {
    if (password[i] < 0x20 || password[i] > 0x7E)
      return "The password may only contain plain letters, digits and symbols.";
  }
  if (server.hasArg("no_password")) c.password = "";
  else if (password.length()) c.password = password;
  return "";
}

void handleSave() {
  if (!requireLogin() || !requireSameSite()) return;

  Config updated = config;
  String error = readSettingsForm(updated);
  if (error.length()) {
    sendMessage(400, "Settings not saved", error, false);
    return;
  }
  if (!saveConfig(updated)) {
    Serial.println("[FS] Failed to save settings");
    sendMessage(500, "Settings not saved", "Writing to the device's storage failed.", false);
    return;
  }

  bool accountChanged = updated.steamId != config.steamId || updated.apiKey != config.apiKey;
  bool pinsChanged = updated.sdaPin != config.sdaPin || updated.sclPin != config.sclPin;
  config = updated;
  needDisplayUpdate = true;
  if (accountChanged) resetStats();

  if (pinsChanged) {
    sendMessage(200, "Settings saved", "Restarting to use the new display pins. "
                "This takes about 20 seconds.", false);
    delay(1000);  // Let the response go out first
    ESP.restart();
  }
  sendMessage(200, "Settings saved", "", true);
}

void handleWifiReset() {
  if (!requireLogin() || !requireSameSite()) return;
  sendMessage(200, "Resetting Wi-Fi...", "Connect to the SteamSetup hotspot to set it up again.", false);
  delay(1000);  // Let the response go out first
  WiFiManager manager;
  manager.resetSettings();
  ESP.restart();
}

/* ================================================================
 * SETUP AND MAIN LOOP
 * ================================================================ */

void setup() {
  Serial.begin(115200);
  Serial.println("\n[SYSTEM] Steam Profile Monitor " FW_VERSION);

  loadConfig();
  resetStats();

  Wire.begin(config.sdaPin, config.sclPin);
  // The last argument keeps the library from restarting I2C on default pins
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, true, false)) {
    Serial.println("[ERROR] Not enough memory for the display");
    while (true) delay(1000);
  }
  display.setTextColor(SSD1306_WHITE);
  display.setTextWrap(false);
  display.clearDisplay();
  display.setCursor(0, 24);
  display.print("  Connecting WiFi...");
  display.display();

  {
    WiFiManager manager;
    manager.setConfigPortalTimeout(180);  // Seconds, then restart and try again
    manager.setAPCallback(configModeCallback);
    if (!manager.autoConnect("SteamSetup")) {
      Serial.println("[WIFI] Not connected, restarting");
      ESP.restart();
    }
  }
  Serial.println("[WIFI] Connected: http://" + WiFi.localIP().toString());

  // The account age needs the current time
  display.clearDisplay();
  display.setCursor(0, 24);
  display.print("  Syncing Time...");
  display.display();
  configTzTime("UTC0", "pool.ntp.org", "time.nist.gov");
  uint32_t start = millis();
  while (time(nullptr) <= 1000000 && millis() - start < 15000) delay(250);
  if (time(nullptr) <= 1000000) Serial.println("[WARN] No time from NTP yet");

  steamClient.useBuiltinCACertBundle();
  steamClient.setHandshakeTimeout(10);  // Seconds
  http.setReuse(true);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  static const char *responseHeaders[] = {"Transfer-Encoding"};
  http.collectHeaders(responseHeaders, 1);

  static const char *requestHeaders[] = {"Origin", "Referer"};
  server.collectHeaders(requestHeaders, 2);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/reset_wifi", HTTP_POST, handleWifiReset);
  server.begin();

  lastPageSwitch = millis();
}

void loop() {
  static bool wasConnected = false;
  static uint32_t lastTick = 0;

  server.handleClient();

  bool isConnected = WiFi.status() == WL_CONNECTED;
  bool isConfigured = config.steamId.length() && config.apiKey.length();
  if (isConnected != wasConnected) {
    wasConnected = isConnected;
    needDisplayUpdate = true;
  }

  if (isConfigured && millis() - lastPageSwitch >= config.rotationSeconds * 1000UL) {
    currentPage = (currentPage + 1) % 3;
    lastPageSwitch = millis();
    needDisplayUpdate = true;
  }

  // Animates the spinner, or the blinking dot while offline
  if (millis() - lastTick >= (isConnected ? 10000UL : 500UL)) {
    lastTick = millis();
    needDisplayUpdate = true;
  }

  // Draw before polling: a request can take a few seconds
  if (needDisplayUpdate) {
    needDisplayUpdate = false;
    if (isConnected && !isConfigured) drawSetupPrompt();
    else drawStats(isConnected);
  }

  if (isConnected && isConfigured) pollSteam();
  delay(20);
}
