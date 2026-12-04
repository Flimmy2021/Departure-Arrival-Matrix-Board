/*
  ============================================================================
  ESP32 HUB75 / HUB75E LED MATRIX AIRPORT DEPARTURE & ARRIVAL BOARD (HAM)
  ============================================================================
  Hardware
   - ESP32 (esp32dev)
   - 4x HUB75E LED Matrix Panels 128x64, 2 Spalten x 2 Reihen = 256x128 (7 Flugzeilen)
   - U-Verkettung: obere Reihe aufrecht links->rechts, untere Reihe ueber Kopf rechts->links

  Benoetigte Bibliotheken (siehe platformio.ini)
   1. ESP32 HUB75 LED MATRIX PANEL DMA Display (mrfaptastic)
   2. Adafruit GFX Library
   3. ArduinoJson (v7.x oder v6.x)

  AirLabs API Key: include/secrets.example.h nach include/secrets.h kopieren
  oder im Web-Interface des Boards eintragen.
  ============================================================================
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <time.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <ESP32-HUB75-VirtualMatrixPanel_T.hpp>

#if __has_include("secrets.h")
#include "secrets.h"
#endif

// ============================================================================
// 1. AIRLABS API KEY (Standardwert aus include/secrets.h, ueberschreibbar im Web-Interface)
// ============================================================================
#ifndef AIRLABS_API_KEY
#define AIRLABS_API_KEY ""
#endif
static const char *API_KEY_PLACEHOLDER = "DEIN_AIRLABS_API_KEY_HIER";

// ============================================================================
// 2. HUB75 / HUB75E PANEL KONFIGURATION
// ============================================================================
#define BOARD_PANEL_RES_X 128 // Breite eines einzelnen Panels
#define BOARD_PANEL_RES_Y 64  // Hoehe eines einzelnen Panels
#define BOARD_PANEL_COLS 2    // 2 Panels nebeneinander
#define BOARD_PANEL_ROWS 2    // 2 Reihen untereinander (U-Form)
#define BOARD_PANEL_CHAIN (BOARD_PANEL_ROWS * BOARD_PANEL_COLS) // 4 Panels in einer DMA-Kette
#define BOARD_SCREEN_W (BOARD_PANEL_RES_X * BOARD_PANEL_COLS)  // 256
#define BOARD_SCREEN_H (BOARD_PANEL_RES_Y * BOARD_PANEL_ROWS)  // 128

// Serpentine / U-Form: ESP -> oben rechts -> oben links -> unten links -> unten rechts.
// Die obere Reihe ist aufrecht, die untere Reihe ist 180 Grad gedreht (ueber Kopf).
// Bei Zickzack-Verkabelung (alle Panels aufrecht) CHAIN_TOP_RIGHT_DOWN_ZZ verwenden.
#define BOARD_CHAIN_TYPE CHAIN_TOP_RIGHT_DOWN

// 1 = Double-Buffering (flackerfrei, braucht viel DMA-RAM -> nur ESP32-S3 empfohlen)
#ifndef BOARD_DOUBLE_BUFFER
#define BOARD_DOUBLE_BUFFER 0
#endif

// Eindeutige Pin-Namen (verhindert Makro-Kollisionen mit ESP32-HUB75-MatrixPanel-I2S-DMA.h)
#define BOARD_R1_PIN 25
#define BOARD_G1_PIN 26
#define BOARD_B1_PIN 27
#define BOARD_R2_PIN 14
#define BOARD_G2_PIN 12
#define BOARD_B2_PIN 13
#define BOARD_A_PIN 23
#define BOARD_B_PIN 19
#define BOARD_C_PIN 5
#define BOARD_D_PIN 17
#define BOARD_E_PIN 18 // Wichtig fuer HUB75E (64px hohe Panels)!
#define BOARD_LAT_PIN 4
#define BOARD_OE_PIN 15
#define BOARD_CLK_PIN 16

using BoardDisplay = VirtualMatrixPanel_T<BOARD_CHAIN_TYPE>;
MatrixPanel_I2S_DMA *dma_display = nullptr;
BoardDisplay *gfx = nullptr;

// ============================================================================
// 3. FARBDEFINITIONEN (RGB565)
// ============================================================================
uint16_t COL_BG;
uint16_t COL_HEADER_BG;
uint16_t COL_AMBER;
uint16_t COL_WHITE;
uint16_t COL_GREEN;
uint16_t COL_RED;
uint16_t COL_CYAN;
uint16_t COL_BELT;
uint16_t COL_DIM;
uint16_t COL_LINE;

// ============================================================================
// 4. EINSTELLUNGEN & DATENSTRUKTUREN
// ============================================================================
Preferences prefs;
WebServer server(80);

struct DaySchedule {
  bool enabled;     // false = ganzer Tag aus
  uint16_t onMin;   // Display an ab (Minuten seit 0:00)
  uint16_t offMin;  // Display aus ab; <= onMin: laeuft bis zu dieser Zeit am Folgetag, gleich = ganztaegig
};

struct BoardConfig {
  String wifiSsid;
  String wifiPass;
  String apiKey;
  String iataCode;
  int matrixHeight;      // 128 oder 64 (Aenderung erfordert Neustart)
  int switchSeconds;     // Wechselintervall Abflug <-> Ankunft (Sekunden)
  int pollMinutes;       // API-Abrufintervall (Minuten)
  int brightness;        // 10..255
  bool codeshareMarquee; // false = Operating Only, true = Smooth Marquee
  String timezone;       // POSIX Zeitzone (wird automatisch aus dem Flughafen ermittelt, Standard CET/CEST)
  String tzIata;         // Flughafen, fuer den timezone ermittelt wurde
  bool scheduleEnabled;  // Zeitplan aktiv: ausserhalb der Zeiten ist das Display aus (keine API-Abrufe)
  DaySchedule schedule[7]; // 0 = Montag ... 6 = Sonntag
  String homeIata;       // Home Airport: Standort des Displays, bestimmt die Zeitzone des Zeitplans
  String homeTz;         // POSIX Zeitzone des Home Airports
  String homeTzIata;     // Flughafen, fuer den homeTz ermittelt wurde
} cfg;

struct FlightEntry {
  String schedTime;       // "14:50"
  String operatingFlight; // "LH2071"
  String allFlights;      // "LH2071  OS7241  LX3611"
  String cityName;        // "PALMA DE MALLORCA"
  String gateOrBelt;      // "C7" oder "14"
  bool isBaggageBelt;
  String statusLabel;     // ON TIME, BOARDING, EST 15:16, DEPARTED, LANDED
  uint16_t statusColor;
  time_t sortTs;
  time_t eventTs = 0; // Zeitpunkt von Start/Landung/Annullierung (Basis fuer die Anzeigedauer)
  uint8_t kind = 0;   // 0 = normal, 1 = gestartet/gelandet, 2 = annulliert
};

// Anzeigedauer nach dem Ereignis in Sekunden
#define SHOW_DEPARTED_SEC 300   // gestartet: 5 min
#define SHOW_LANDED_SEC 600     // gelandet: 10 min
#define SHOW_CANCELLED_SEC 3600 // annulliert: 1 h
#define MAX_FINISHED_ROWS 2     // gestartet/gelandet: hoechstens 2 Zeilen
#define DELAYED_AFTER_SEC 900   // Abflug nicht gestartet, 15 min nach Plan: DELAYED
#define STALE_DEPARTURE_SEC 7200 // nicht aktualisierte Abfluege nach 2 h ausblenden

// Codeshare-Marquee: Frames fuer die statische Anzeige des operierenden Flugs und Scroll-Tempo
// Jeder Frame = 90 ms  →  50 Frames ≈ 4,5 s Pause,  2 px/Frame ≈ 22 px/s
#define CS_PAUSE_FRAMES  50
#define CS_SCROLL_PX_PER_FRAME 2

// Lokale Zeit eines AirLabs-Textes "YYYY-MM-DD HH:MM" (Flughafenzeit = eingestellte Zeitzone) als Unix-Zeit
time_t parseLocalTs(const char *s) {
  int y, mo, d, h, mi;
  if (!s || sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5) return 0;
  struct tm t = {};
  t.tm_year = y - 1900;
  t.tm_mon = mo - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_isdst = -1;
  return mktime(&t);
}

bool isTimeValid() {
  return time(nullptr) > 1700000000; // vor der NTP-Synchronisation liegt die Uhr bei 1970
}

bool isEntryExpired(const FlightEntry &e, time_t now) {
  if (e.kind == 0 || e.eventTs <= 0) return false;
  long limit = e.kind == 2 ? SHOW_CANCELLED_SEC : (e.statusLabel == "DEPARTED" ? SHOW_DEPARTED_SEC : SHOW_LANDED_SEC);
  return (now - e.eventTs) > limit;
}

#define MAX_FLIGHTS 12
FlightEntry depFlights[MAX_FLIGHTS];
int depCount = 0;

FlightEntry arrFlights[MAX_FLIGHTS];
int arrCount = 0;

bool showDepartures = true;
bool isLiveApiData = false;
bool apModeActive = false;
bool animNeeded = false; // wird beim Rendern gesetzt, wenn ein Text scrollen muss
bool refreshRequested = false; // vom Web-Interface gesetzt, loop() ruft dann die API ab
bool displayOn = true; // false = laut Zeitplan dunkel: keine Ausgabe, keine API-Abrufe
unsigned long lastSchedCheckMs = 0;  // letzte Auswertung des Zeitplans
unsigned long lastHomeTzTryMs = 0;   // letzter Versuch, die Zeitzone des Home Airports zu ermitteln
String lastApiStatus = "Initialisiere...";
unsigned long infoUntilMs = 0; // solange millis() darunter liegt, zeigt das Display den Verbindungs-Infoschirm
String lastClockStr = "";
static const char *AP_SSID = "AIRPORT-BOARD-SETUP";
String apIpStr = "192.168.4.1";

unsigned long lastSwitchMs = 0;
unsigned long lastPollMs = 0;
unsigned long lastAnimMs = 0;
uint32_t animFrame = 0;

// ============================================================================
// 5. IATA -> ENGLISCHE STAEDTENAMEN
// ============================================================================
struct CityMap {
  const char *iata;
  const char *name;
};
const CityMap CITY_LOOKUP[] = {
    {"HAM", "HAMBURG"}, {"FRA", "FRANKFURT"}, {"MUC", "MUNICH"}, {"BER", "BERLIN"},
    {"DUS", "DUSSELDORF"}, {"CGN", "COLOGNE"}, {"STR", "STUTTGART"}, {"NUE", "NUREMBERG"},
    {"ZRH", "ZURICH"}, {"GVA", "GENEVA"}, {"BSL", "BASEL"}, {"VIE", "VIENNA"},
    {"SZG", "SALZBURG"}, {"INN", "INNSBRUCK"}, {"LHR", "LONDON"}, {"LGW", "LONDON"},
    {"STN", "LONDON"}, {"LCY", "LONDON"}, {"MAN", "MANCHESTER"}, {"EDI", "EDINBURGH"},
    {"DUB", "DUBLIN"}, {"CDG", "PARIS"}, {"ORY", "PARIS"}, {"NCE", "NICE"},
    {"LYS", "LYON"}, {"AMS", "AMSTERDAM"}, {"BRU", "BRUSSELS"}, {"LUX", "LUXEMBOURG"},
    {"CPH", "COPENHAGEN"}, {"BLL", "BILLUND"}, {"OSL", "OSLO"}, {"BGO", "BERGEN"},
    {"ARN", "STOCKHOLM"}, {"GOT", "GOTHENBURG"}, {"HEL", "HELSINKI"}, {"RIX", "RIGA"},
    {"TLL", "TALLINN"}, {"VNO", "VILNIUS"}, {"KEF", "REYKJAVIK"}, {"MAD", "MADRID"},
    {"BCN", "BARCELONA"}, {"PMI", "PALMA DE MALLORCA"}, {"AGP", "MALAGA"},
    {"ALC", "ALICANTE"}, {"VLC", "VALENCIA"}, {"IBZ", "IBIZA"}, {"LPA", "GRAN CANARIA"},
    {"TFS", "TENERIFE"}, {"LIS", "LISBON"}, {"OPO", "PORTO"}, {"FAO", "FARO"},
    {"FCO", "ROME"}, {"MXP", "MILAN"}, {"LIN", "MILAN"}, {"VCE", "VENICE"},
    {"BLQ", "BOLOGNA"}, {"NAP", "NAPLES"}, {"CTA", "CATANIA"}, {"ATH", "ATHENS"},
    {"SKG", "THESSALONIKI"}, {"HER", "HERAKLION"}, {"RHO", "RHODES"}, {"LCA", "LARNACA"},
    {"MLA", "MALTA"}, {"WAW", "WARSAW"}, {"KRK", "KRAKOW"}, {"GDN", "GDANSK"},
    {"PRG", "PRAGUE"}, {"BUD", "BUDAPEST"}, {"OTP", "BUCHAREST"}, {"SOF", "SOFIA"},
    {"ZAG", "ZAGREB"}, {"SPU", "SPLIT"}, {"DBV", "DUBROVNIK"}, {"BEG", "BELGRADE"},
    {"IST", "ISTANBUL"}, {"SAW", "ISTANBUL"}, {"AYT", "ANTALYA"}, {"ADB", "IZMIR"},
    {"DXB", "DUBAI"}, {"DOH", "DOHA"}, {"HRG", "HURGHADA"}, {"JFK", "NEW YORK JFK"},
    {"LGA", "NEW YORK LGA"}, {"EWR", "NEWARK"}, {"YYZ", "TORONTO"}, {"SIN", "SINGAPORE"}, {"HND", "TOKYO HANEDA"},
    {"NRT", "TOKYO NARITA"}, {"KIX", "OSAKA"}, {"ITM", "OSAKA ITAMI"}, {"ICN", "SEOUL"}, {"GMP", "SEOUL GIMPO"},
    {"PEK", "BEIJING"}, {"PKX", "BEIJING DAXING"}, {"PVG", "SHANGHAI"}, {"SHA", "SHANGHAI HONGQIAO"}, {"CAN", "GUANGZHOU"},
    {"SZX", "SHENZHEN"}, {"CTU", "CHENGDU"}, {"HGH", "HANGZHOU"}, {"XIY", "XIAN"}, {"CKG", "CHONGQING"},
    {"HKG", "HONG KONG"}, {"MFM", "MACAU"}, {"TPE", "TAIPEI"}, {"TSA", "TAIPEI SONGSHAN"}, {"BKK", "BANGKOK"},
    {"DMK", "BANGKOK DON MUEANG"}, {"HKT", "PHUKET"}, {"CNX", "CHIANG MAI"}, {"USM", "KOH SAMUI"}, {"KUL", "KUALA LUMPUR"},
    {"PEN", "PENANG"}, {"CGK", "JAKARTA"}, {"DPS", "BALI"}, {"SUB", "SURABAYA"}, {"MNL", "MANILA"},
    {"CEB", "CEBU"}, {"SGN", "HO CHI MINH CITY"}, {"HAN", "HANOI"}, {"DAD", "DA NANG"}, {"REP", "SIEM REAP"},
    {"PNH", "PHNOM PENH"}, {"RGN", "YANGON"}, {"DEL", "DELHI"}, {"BOM", "MUMBAI"}, {"BLR", "BANGALORE"},
    {"MAA", "CHENNAI"}, {"HYD", "HYDERABAD"}, {"CCU", "KOLKATA"}, {"GOI", "GOA"}, {"CMB", "COLOMBO"},
    {"MLE", "MALE"}, {"KTM", "KATHMANDU"}, {"DAC", "DHAKA"}, {"KHI", "KARACHI"}, {"LHE", "LAHORE"},
    {"ISB", "ISLAMABAD"}, {"AUH", "ABU DHABI"}, {"SHJ", "SHARJAH"}, {"MCT", "MUSCAT"}, {"BAH", "BAHRAIN"},
    {"KWI", "KUWAIT"}, {"JED", "JEDDAH"}, {"RUH", "RIYADH"}, {"AMM", "AMMAN"}, {"TLV", "TEL AVIV"},
    {"BEY", "BEIRUT"}, {"IKA", "TEHRAN"}, {"TBS", "TBILISI"}, {"EVN", "YEREVAN"}, {"GYD", "BAKU"},
    {"TAS", "TASHKENT"}, {"ALA", "ALMATY"}, {"SVO", "MOSCOW"}, {"DME", "MOSCOW"}, {"LED", "SAINT PETERSBURG"},
    {"KBP", "KYIV"}, {"CAI", "CAIRO"}, {"SSH", "SHARM EL SHEIKH"}, {"CMN", "CASABLANCA"}, {"RAK", "MARRAKECH"},
    {"TUN", "TUNIS"}, {"ALG", "ALGIERS"}, {"LOS", "LAGOS"}, {"ACC", "ACCRA"}, {"ADD", "ADDIS ABABA"},
    {"NBO", "NAIROBI"}, {"DAR", "DAR ES SALAAM"}, {"JNB", "JOHANNESBURG"}, {"CPT", "CAPE TOWN"}, {"MRU", "MAURITIUS"},
    {"ACE", "LANZAROTE"}, {"FUE", "FUERTEVENTURA"}, {"SPC", "LA PALMA"}, {"TFN", "TENERIFE NORTH"}, {"MAH", "MENORCA"},
    {"SVQ", "SEVILLE"}, {"BIO", "BILBAO"}, {"FNC", "MADEIRA"}, {"PDL", "AZORES"}, {"KGS", "KOS"},
    {"CFU", "CORFU"}, {"JTR", "SANTORINI"}, {"JMK", "MYKONOS"}, {"CHQ", "CHANIA"}, {"BRI", "BARI"},
    {"PMO", "PALERMO"}, {"FLR", "FLORENCE"}, {"TRN", "TURIN"}, {"PSA", "PISA"}, {"OLB", "OLBIA"},
    {"TIV", "TIVAT"}, {"TIA", "TIRANA"}, {"SKP", "SKOPJE"}, {"SJJ", "SARAJEVO"}, {"LJU", "LJUBLJANA"},
    {"TRD", "TRONDHEIM"}, {"SVG", "STAVANGER"}, {"TOS", "TROMSO"}, {"AAR", "AARHUS"}, {"MMX", "MALMO"},
    {"LAX", "LOS ANGELES"}, {"SFO", "SAN FRANCISCO"}, {"ORD", "CHICAGO"}, {"ATL", "ATLANTA"}, {"MIA", "MIAMI"},
    {"BOS", "BOSTON"}, {"IAD", "WASHINGTON DULLES"}, {"DCA", "WASHINGTON REAGAN"}, {"DFW", "DALLAS"}, {"IAH", "HOUSTON"},
    {"SEA", "SEATTLE"}, {"LAS", "LAS VEGAS"}, {"MCO", "ORLANDO"}, {"PHL", "PHILADELPHIA"}, {"DEN", "DENVER"},
    {"YVR", "VANCOUVER"}, {"YUL", "MONTREAL"}, {"MEX", "MEXICO CITY"}, {"CUN", "CANCUN"}, {"PTY", "PANAMA CITY"},
    {"BOG", "BOGOTA"}, {"LIM", "LIMA"}, {"SCL", "SANTIAGO"}, {"GRU", "SAO PAULO"}, {"GIG", "RIO DE JANEIRO"},
    {"EZE", "BUENOS AIRES"}, {"HAV", "HAVANA"}, {"PUJ", "PUNTA CANA"}, {"SYD", "SYDNEY"}, {"MEL", "MELBOURNE"},
    {"BNE", "BRISBANE"}, {"PER", "PERTH"}, {"AKL", "AUCKLAND"}};

// Unbekannte Flughaefen werden per AirLabs /airports nachgeschlagen und dauerhaft im NVM gemerkt
#define MAX_PENDING_CITIES 4
#define MAX_FAILED_CITIES 8
String pendingCities[MAX_PENDING_CITIES];
int pendingCityCount = 0;
String failedCities[MAX_FAILED_CITIES]; // in dieser Laufzeit erfolglos abgefragt -> nicht erneut versuchen
int failedCityCount = 0;

static bool lookupCachedCity(const String &code, String &out) {
  Preferences cityPrefs;
  if (!cityPrefs.begin("airport_city_v3", false)) return false;
  out = cityPrefs.isKey(code.c_str()) ? cityPrefs.getString(code.c_str(), "") : String("");
  cityPrefs.end();
  return out.length() > 0;
}

static void queueCityLookup(const String &code) {
  if (pendingCityCount >= MAX_PENDING_CITIES) return;
  for (int i = 0; i < pendingCityCount; i++) {
    if (pendingCities[i] == code) return;
  }
  for (int i = 0; i < failedCityCount; i++) {
    if (failedCities[i] == code) return;
  }
  pendingCities[pendingCityCount++] = code;
}

String resolveCityName(const String &iata) {
  String code = iata;
  code.toUpperCase();
  int count = sizeof(CITY_LOOKUP) / sizeof(CITY_LOOKUP[0]);
  for (int i = 0; i < count; i++) {
    if (code == CITY_LOOKUP[i].iata) {
      return String(CITY_LOOKUP[i].name);
    }
  }
  if (code.length() == 3) {
    String cached;
    if (lookupCachedCity(code, cached)) return cached;
    queueCityLookup(code);
  }
  return code.length() > 0 ? code : "---";
}

// ============================================================================
// 6. HILFSFUNKTIONEN FUER ZEIT & KONFIGURATION
// ============================================================================
void loadConfig() {
  prefs.begin("airport_cfg", true);
  cfg.wifiSsid = prefs.getString("ssid", "");
  cfg.wifiPass = prefs.getString("pass", "");
  cfg.apiKey = prefs.getString("api_key", AIRLABS_API_KEY);
  cfg.iataCode = prefs.getString("iata", "HAM");
  cfg.matrixHeight = BOARD_SCREEN_H; // feste Hardware: 256x128
  cfg.switchSeconds = prefs.getInt("sw_sec", 15);
  cfg.pollMinutes = prefs.getInt("poll_min", 10);
  cfg.brightness = prefs.getInt("bright", 90);
  cfg.codeshareMarquee = prefs.getBool("cs_marq", false);
  cfg.timezone = prefs.getString("tz", "CET-1CEST,M3.5.0,M10.5.0/3");
  cfg.tzIata = prefs.getString("tz_iata", "");
  cfg.scheduleEnabled = prefs.getBool("sch_on", false);
  for (int i = 0; i < 7; i++) {
    char key[8];
    snprintf(key, sizeof(key), "sch_d%d", i);
    // Standard: 07:00-23:00, alle Tage aktiv
    const uint32_t packed = prefs.getUInt(key, (1UL << 31) | (420UL << 16) | 1380UL);
    cfg.schedule[i].enabled = (packed >> 31) & 1;
    cfg.schedule[i].onMin = (packed >> 16) & 0x7FF;
    cfg.schedule[i].offMin = packed & 0xFFFF;
  }
  cfg.homeIata = prefs.getString("home", "");
  cfg.homeTz = prefs.getString("home_tz", "");
  cfg.homeTzIata = prefs.getString("home_tz_iata", "");
  prefs.end();

  // Alte Namenscaches (enthielten ungekuerzte Flughafennamen) werden nicht mehr genutzt
  for (const char *oldNs : {"airport_city", "airport_city_v2"}) {
    Preferences oldCityCache;
    if (oldCityCache.begin(oldNs, false)) {
      oldCityCache.clear();
      oldCityCache.end();
    }
  }
}

void saveConfig() {
  prefs.begin("airport_cfg", false);
  prefs.putString("ssid", cfg.wifiSsid);
  prefs.putString("pass", cfg.wifiPass);
  prefs.putString("api_key", cfg.apiKey);
  prefs.putString("iata", cfg.iataCode);
  prefs.putInt("sw_sec", cfg.switchSeconds);
  prefs.putInt("poll_min", cfg.pollMinutes);
  prefs.putInt("bright", cfg.brightness);
  prefs.putBool("cs_marq", cfg.codeshareMarquee);
  prefs.putString("tz", cfg.timezone);
  prefs.putBool("sch_on", cfg.scheduleEnabled);
  for (int i = 0; i < 7; i++) {
    char key[8];
    snprintf(key, sizeof(key), "sch_d%d", i);
    prefs.putUInt(key, ((uint32_t)cfg.schedule[i].enabled << 31) | ((uint32_t)cfg.schedule[i].onMin << 16) | cfg.schedule[i].offMin);
  }
  prefs.putString("home", cfg.homeIata);
  prefs.putString("home_tz", cfg.homeTz);
  prefs.putString("home_tz_iata", cfg.homeTzIata);
  prefs.end();
}

String getCurrentClockHHMM() {
  struct tm timeinfo;
  // Timeout 0: kein Blockieren, solange NTP noch nicht synchronisiert ist
  if (!getLocalTime(&timeinfo, 0)) {
    return "--:--";
  }
  char buf[6];
  strftime(buf, sizeof(buf), "%H:%M", &timeinfo);
  return String(buf);
}

String extractHHMM(const char *dtStr) {
  if (!dtStr) return "--:--";
  String s(dtStr);
  int spaceIdx = s.indexOf(' ');
  if (spaceIdx >= 0 && (int)s.length() >= spaceIdx + 6) {
    return s.substring(spaceIdx + 1, spaceIdx + 6);
  }
  return s.length() >= 5 ? s.substring(0, 5) : "--:--";
}

String htmlEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  }
  return out;
}

// ============================================================================
// 7. DEMO-DATEN (FALLS KEY NOCH NICHT GESETZT ODER KEIN INTERNET)
// ============================================================================
void loadDemoData() {
  time_t now;
  time(&now);

  depCount = 7;
  depFlights[0] = {"14:25", "LH2061", "LH2061", "MUNICH", "A19", false, "DEPARTED", COL_CYAN, now - 120};
  depFlights[1] = {"14:50", "AZ3855", "AZ3855  BT1057", "ZURICH", "C7", false, "EST 15:16", COL_AMBER, now + 480};
  depFlights[2] = {"15:05", "LH2071", "LH2071  OS7241  LX3611", "MUNICH", "A17", false, "BOARDING", COL_GREEN, now + 1080};
  depFlights[3] = {"15:20", "BA965", "BA965  IB7412", "LONDON", "C04", false, "ON TIME", COL_GREEN, now + 1920};
  depFlights[4] = {"15:35", "KL1780", "KL1780", "AMSTERDAM", "B52", false, "ON TIME", COL_GREEN, now + 2700};
  depFlights[5] = {"15:50", "SK652", "SK652  LH6214", "COPENHAGEN", "A22", false, "ON TIME", COL_GREEN, now + 3480};
  depFlights[6] = {"16:10", "EW7584", "EW7584", "PALMA DE MALLORCA", "B44", false, "ON TIME", COL_GREEN, now + 4320};

  arrCount = 7;
  arrFlights[0] = {"14:30", "LX1056", "LX1056", "ZURICH", "14", true, "LANDED", COL_GREEN, now - 240};
  arrFlights[1] = {"14:55", "LH014", "LH014  UA8841  AC9102", "FRANKFURT", "04", true, "APPROACH", COL_CYAN, now + 420};
  arrFlights[2] = {"15:10", "EW7041", "EW7041", "VIENNA", "09", true, "EST 15:28", COL_AMBER, now + 1140};
  arrFlights[3] = {"15:25", "FR408", "FR408", "LONDON", "02", true, "APPROACH", COL_CYAN, now + 1800};
  arrFlights[4] = {"15:40", "AY1423", "AY1423", "HELSINKI", "11", true, "ON TIME", COL_GREEN, now + 2700};
  arrFlights[5] = {"15:55", "IB3272", "IB3272", "MADRID", "07", true, "ON TIME", COL_GREEN, now + 3600};
  arrFlights[6] = {"16:15", "EW7585", "EW7585", "PALMA DE MALLORCA", "15", true, "ON TIME", COL_GREEN, now + 4500};

  isLiveApiData = false;
}

// ============================================================================
// 8. AIRLABS API ABRUFEN & PARSEN (INKL. 5-MIN-REGEL & CODESHARE-GRUPPIERUNG)
// ============================================================================
// Stream-Adapter fuer ArduinoJson: wartet auf Daten, solange die TLS-Verbindung offen ist.
// Client::read() liefert sonst bei kurzen Luecken im Datenstrom -1, was der Parser als Ende wertet.
class WaitingStream : public Stream {
 public:
  explicit WaitingStream(Client &c) : client_(c) {}
  uint32_t bytesRead = 0;

  int available() override { return client_.available(); }
  int read() override {
    if (!waitForData()) return -1;
    bytesRead++;
    return client_.read();
  }
  int peek() override { return waitForData() ? client_.peek() : -1; }
  size_t readBytes(char *buffer, size_t length) override {
    size_t n = 0;
    while (n < length) {
      int c = read();
      if (c < 0) break;
      buffer[n++] = (char)c;
    }
    return n;
  }
  size_t write(uint8_t) override { return 0; }
  void flush() override {}

 private:
  bool waitForData() {
    unsigned long start = millis();
    while (client_.available() == 0) {
      if (!client_.connected() || millis() - start > 10000) return false;
      delay(1);
    }
    return true;
  }
  Client &client_;
};

// Kontingent des API-Keys: AirLabs liefert es in jeder Antwort unter request.key mit
int apiQuotaUsed = -1;      // limits_total = VERBLEIBENDE Anfragen (-1 = noch unbekannt)
int apiQuotaLimit = 0;      // limits_by_month
String apiKeyExpiry = "";   // "DD.MM." aus request.key.expired

static void parseApiQuota(const String &s) {
  int k = s.indexOf("\"limits_by_month\":");
  if (k >= 0) apiQuotaLimit = s.substring(k + 18).toInt();
  k = s.indexOf("\"limits_total\":");
  if (k >= 0) apiQuotaUsed = s.substring(k + 15).toInt();
  k = s.indexOf("\"expired\":\"");
  if (k >= 0 && (int)s.length() >= k + 11 + 10) {
    String d = s.substring(k + 11, k + 21); // YYYY-MM-DD
    apiKeyExpiry = d.substring(8, 10) + "." + d.substring(5, 7) + ".";
  }
}

// Free-Keys liefern pro Abruf nur die ersten ~100 Eintraege und erlauben kein offset-Blaettern. Bei grossen
// Flughaefen (z.B. FRA, ~900 Fluege) liegen darin fast nur schon gestartete/gelandete Fluege.
// Dann werden gezielt die haeufigsten Airlines (airline_iata-Filter) nachgeladen, die auch kommende Fluege enthalten.
#define API_FULL_PAGE_ITEMS 50 // ab so vielen Eintraegen gilt die Antwort als moeglicherweise abgeschnitten
#define API_TOP_AIRLINES 4     // Anzahl der Airlines fuer den Zusatzabruf

// airlines leer: normaler Abruf, beginnt die Liste neu. Sonst Zusatzabruf nur dieser Airlines (z.B. "LH,UA"), ergaenzt die Liste.
// pageItems = Anzahl gelieferter Fluege, topAirlines = haeufigste Airline-Codes der Antwort (kommagetrennt).
bool fetchAirLabsEndpoint(bool isDeparture, FlightEntry *targetArr, int &targetCount, const String &airlines = "", int *pageItems = nullptr,
                          String *topAirlines = nullptr) {
  String key = cfg.apiKey;
  key.trim();
  if (key.length() < 10 || key == API_KEY_PLACEHOLDER) {
    lastApiStatus = "Demo-Modus (Kein API-Key eingetragen)";
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure(); // AirLabs HTTPS ohne Zertifikats-Pinning

  HTTPClient http;
  http.useHTTP10(true); // verhindert Chunked-Encoding, das den Stream-Parser stoeren wuerde
  http.setTimeout(10000);
  String param = isDeparture ? "dep_iata=" : "arr_iata=";
  // _fields: nur die benoetigten Felder abrufen (Antwort wird ca. 3x kleiner, schont RAM und TLS-Verbindung)
  String url = "https://airlabs.co/api/v9/schedules?" + param + cfg.iataCode + "&api_key=" + key;
  if (airlines.length() > 0) url += "&airline_iata=" + airlines;
  url += "&_fields=flight_iata,cs_flight_iata,dep_iata,arr_iata,dep_gate,arr_gate,arr_baggage,dep_time,arr_time,"
         "dep_estimated,arr_estimated,dep_actual,arr_actual,dep_time_ts,arr_time_ts,dep_actual_ts,arr_actual_ts,status,delayed,dep_delayed,arr_delayed";

  if (!http.begin(client, url)) {
    lastApiStatus = "HTTPS Verbindung fehlgeschlagen";
    return false;
  }

  unsigned long t0 = millis();
  Serial.printf("AirLabs %s: Abruf startet, Heap frei %u, groesster Block %u\n", isDeparture ? "dep" : "arr", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    char tlsErr[80] = "";
    client.lastError(tlsErr, sizeof(tlsErr));
    lastApiStatus = "HTTP Fehler " + String(httpCode) + " (" + HTTPClient::errorToString(httpCode) + ")";
    Serial.printf("AirLabs %s: %s | TLS: %s | Heap frei %u, groesster Block %u\n", isDeparture ? "dep" : "arr", lastApiStatus.c_str(), tlsErr,
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    http.end();
    return false;
  }

  time_t now;
  time(&now);
  const bool timeValid = isTimeValid();
  int itemsTotal = 0;
  if (airlines.length() == 0) targetCount = 0;

  // Haeufigkeit der Airline-Codes (erste 2 Zeichen der Flugnummer) fuer den Zusatzabruf
  char carrierCode[16][3] = {};
  int carrierCount[16] = {};
  int carrierN = 0;

  // Verarbeitet einen einzelnen Flug-Eintrag (Filterung, Codeshare-Gruppierung, Statusermittlung)
  auto processItem = [&](JsonObject item) {
    itemsTotal++;
    const char *fIataRaw = item["flight_iata"] | "";
    String fIata(fIataRaw);
    fIata.trim();
    if (fIata.length() == 0) return;
    if (fIata.length() >= 2) {
      int ci = 0;
      while (ci < carrierN && strncmp(carrierCode[ci], fIata.c_str(), 2) != 0) ci++;
      if (ci == carrierN && carrierN < 16) {
        strncpy(carrierCode[carrierN], fIata.c_str(), 2);
        carrierN++;
      }
      if (ci < carrierN) carrierCount[ci]++;
    }

    String status(item["status"] | "scheduled");
    status.toLowerCase();

    time_t schedTs = isDeparture ? (item["dep_time_ts"] | 0L) : (item["arr_time_ts"] | 0L);
    time_t actualTs = isDeparture ? (item["dep_actual_ts"] | 0L) : (item["arr_actual_ts"] | 0L);
    // Fehlen Unix-Zeitstempel in der Antwort, werden sie aus den lokalen Zeittexten berechnet
    if (schedTs == 0) schedTs = parseLocalTs(item[isDeparture ? "dep_time" : "arr_time"].as<const char *>());
    if (actualTs == 0) actualTs = parseLocalTs(item[isDeparture ? "dep_actual" : "arr_actual"].as<const char *>());
    const time_t estTs = parseLocalTs(item[isDeparture ? "dep_estimated" : "arr_estimated"].as<const char *>());
    const bool cancelled = status == "cancelled";
    const bool done = !cancelled && (isDeparture ? (status == "active" || status == "landed" || actualTs > 0) : status == "landed");
    const time_t eventTs = actualTs > 0 ? actualTs : (estTs > 0 ? estTs : schedTs);

    if (timeValid) {
      // Gestartet/gelandet/annulliert nur begrenzte Zeit nach dem Ereignis anzeigen
      if (cancelled && eventTs > 0 && (now - eventTs > SHOW_CANCELLED_SEC)) return;
      if (done && eventTs > 0 && (now - eventTs > (isDeparture ? SHOW_DEPARTED_SEC : SHOW_LANDED_SEC))) return;
      // Verspaetete, nicht aktualisierte Fluege nicht ewig stehen lassen
      if (!cancelled && !done && schedTs > 0) {
        if (isDeparture && (now - schedTs > STALE_DEPARTURE_SEC) && status == "scheduled") return;
        if (!isDeparture && (now - schedTs > 2700) && status != "active") return;
      }
    }

    String remoteIata = isDeparture ? String(item["arr_iata"] | "") : String(item["dep_iata"] | "");
    String city = resolveCityName(remoteIata);
    String schedHHMM = isDeparture ? extractHHMM(item["dep_time"].as<const char *>()) : extractHHMM(item["arr_time"].as<const char *>());
    const char *csRaw = item["cs_flight_iata"].as<const char *>();
    bool hasCs = csRaw && strlen(csRaw) > 0 && String(csRaw) != fIata;

    // Codeshare-Erkennung: Gleiche Stadt & gleiche Uhrzeit zusammenfassen
    int existingIdx = -1;
    for (int i = 0; i < targetCount; i++) {
      if (targetArr[i].cityName == city && targetArr[i].schedTime == schedHHMM) {
        existingIdx = i;
        break;
      }
    }

    if (existingIdx >= 0) {
      // Codeshare an bestehenden Eintrag anhaengen
      if (targetArr[existingIdx].allFlights.indexOf(fIata) < 0) {
        targetArr[existingIdx].allFlights += "  " + fIata;
      }
      // Falls dieser Eintrag der Operating Carrier ist (kein cs_flight_iata gesetzt), nach vorn setzen
      if (!hasCs) {
        targetArr[existingIdx].operatingFlight = fIata;
      }
      return;
    }

    FlightEntry entry;
    entry.schedTime = schedHHMM;
    entry.operatingFlight = fIata;
    entry.allFlights = fIata;
    if (hasCs) {
      entry.allFlights += "  " + String(csRaw);
    }
    entry.cityName = city;
    entry.sortTs = schedTs;

    // Gate (ohne Terminal) bzw. Belt bei Arrivals
    if (isDeparture) {
      const char *g = item["dep_gate"].as<const char *>();
      entry.gateOrBelt = (g && strlen(g) > 0) ? String(g) : "-";
      entry.isBaggageBelt = false;
    } else {
      const char *b = item["arr_baggage"].as<const char *>();
      const char *g = item["arr_gate"].as<const char *>();
      if (b && strlen(b) > 0) {
        entry.gateOrBelt = String(b);
        entry.isBaggageBelt = true;
      } else if (g && strlen(g) > 0) {
        entry.gateOrBelt = String(g);
        entry.isBaggageBelt = false;
      } else {
        entry.gateOrBelt = "-";
        entry.isBaggageBelt = false;
      }
    }

    int delayMin = isDeparture ? (item["dep_delayed"] | (item["delayed"] | 0))
                               : (item["arr_delayed"] | (item["delayed"] | 0));
    String estHHMM = isDeparture ? extractHHMM(item["dep_estimated"].as<const char *>()) : extractHHMM(item["arr_estimated"].as<const char *>());

    if (status == "cancelled") {
      entry.statusLabel = "CANCELLED";
      entry.statusColor = COL_RED;
    } else if (status == "landed") {
      entry.statusLabel = "LANDED";
      entry.statusColor = COL_GREEN;
    } else if (status == "active") {
      if (isDeparture) {
        entry.statusLabel = "DEPARTED";
        entry.statusColor = COL_CYAN;
      } else if (delayMin > 10 && estHHMM != "--:--") {
        entry.statusLabel = "EST " + estHHMM;
        entry.statusColor = COL_AMBER;
      } else {
        entry.statusLabel = "APPROACH";
        entry.statusColor = COL_CYAN;
      }
    } else if (isDeparture && done) {
      entry.statusLabel = "DEPARTED";
      entry.statusColor = COL_CYAN;
    } else if (delayMin > 5 && estHHMM != "--:--") {
      entry.statusLabel = "EST " + estHHMM;
      entry.statusColor = COL_AMBER;
    } else {
      entry.statusLabel = "ON TIME";
      entry.statusColor = COL_GREEN;
    }

    entry.kind = cancelled ? 2 : (done ? 1 : 0);
    entry.eventTs = eventTs;

    if (targetCount < MAX_FLIGHTS) {
      targetArr[targetCount++] = entry;
    } else {
      // Liste voll: spaetesten Flug verdraengen, falls der neue frueher startet
      int latest = 0;
      for (int i = 1; i < targetCount; i++) {
        if (targetArr[i].sortTs > targetArr[latest].sortTs) latest = i;
      }
      if (entry.sortTs < targetArr[latest].sortTs) targetArr[latest] = entry;
    }
  };

  // Antwort einlesen. Kleine Antworten (z.B. Fehlermeldungen) komplett parsen. Grosse Flugplaene
  // werden Objekt fuer Objekt gestreamt: ein Gesamtdokument passt nach dem TLS-Aufbau nicht in den Heap.
  int bodyLen = http.getSize();
  uint32_t streamedBytes = 0;
  String apiErrorMsg;
  String head; // Anfang der Antwort, um Fehlermeldungen im Stream zu finden
  bool parseFailed = false;
  String parseErrText;

  if (bodyLen > 0 && bodyLen < 4096) {
    String body = http.getString();
    streamedBytes = body.length();
    parseApiQuota(body);
#if ARDUINOJSON_VERSION_MAJOR >= 7
    JsonDocument doc;
#else
    DynamicJsonDocument doc(8192);
#endif
    DeserializationError err = deserializeJson(doc, body);
    const char *apiError = doc["error"]["message"] | static_cast<const char *>(nullptr);
    if (apiError) {
      apiErrorMsg = apiError;
    } else if (err) {
      parseFailed = true;
      parseErrText = err.c_str();
    } else {
      for (JsonObject item : doc["response"].as<JsonArray>()) processItem(item);
    }
  } else {
    WaitingStream body(http.getStream());
#if ARDUINOJSON_VERSION_MAJOR >= 7
    JsonDocument itemDoc;
#else
    StaticJsonDocument<1536> itemDoc;
#endif
    // Tiefe: { = 1, "response":[ = 2, einzelner Flug { = 3
    String obj;
    obj.reserve(768);
    int depth = 0;
    bool inStr = false, esc = false, overflow = false;
    for (;;) {
      int c = body.read();
      if (c < 0) break;
      if (head.length() < 700) head += (char)c;
      const bool inItemBefore = depth >= 3;
      if (inStr) {
        if (esc) esc = false;
        else if (c == '\\') esc = true;
        else if (c == '"') inStr = false;
      } else if (c == '"') {
        inStr = true;
      } else if (c == '{' || c == '[') {
        depth++;
      } else if (c == '}' || c == ']') {
        depth--;
      }
      if (!inItemBefore && depth == 3) obj = "";
      if (inItemBefore || depth >= 3) {
        if (obj.length() < 2048) obj += (char)c;
        else overflow = true;
      }
      if (inItemBefore && depth == 2) {
        if (!overflow && !deserializeJson(itemDoc, obj)) processItem(itemDoc.as<JsonObject>());
        obj = "";
        overflow = false;
      }
    }
    streamedBytes = body.bytesRead;
    parseApiQuota(head);
    if (itemsTotal == 0) {
      int m = head.indexOf("\"message\"");
      if (m >= 0) {
        int q1 = head.indexOf('"', head.indexOf(':', m) + 1);
        int q2 = q1 >= 0 ? head.indexOf('"', q1 + 1) : -1;
        if (q2 > q1) apiErrorMsg = head.substring(q1 + 1, q2);
      }
    }
  }
  char tlsErr[80] = "";
  client.lastError(tlsErr, sizeof(tlsErr));
  http.end();
  Serial.printf("AirLabs %s: HTTP %d, Content-Length %d, gelesen %u in %lu ms, %d Eintraege, TLS: %s\n", isDeparture ? "dep" : "arr", httpCode, bodyLen,
                (unsigned)streamedBytes, millis() - t0, itemsTotal, tlsErr);

  if (apiErrorMsg.length() > 0) {
    lastApiStatus = "AirLabs: " + apiErrorMsg;
    return false;
  }
  if (parseFailed) {
    lastApiStatus = "JSON Parse Fehler " + parseErrText;
    return false;
  }
  if (pageItems) *pageItems = itemsTotal;
  if (topAirlines) {
    *topAirlines = "";
    for (int n = 0; n < API_TOP_AIRLINES; n++) {
      int best = -1;
      for (int i = 0; i < carrierN; i++) {
        if (carrierCount[i] > 0 && (best < 0 || carrierCount[i] > carrierCount[best])) best = i;
      }
      if (best < 0) break;
      if (topAirlines->length() > 0) *topAirlines += ",";
      *topAirlines += carrierCode[best];
      carrierCount[best] = 0;
    }
  }
  if (itemsTotal == 0 && airlines.length() == 0) {
    lastApiStatus = "Leere API-Antwort";
    return false;
  }

  // Chronologisch sortieren
  for (int i = 0; i < targetCount - 1; i++) {
    for (int j = i + 1; j < targetCount; j++) {
      if (targetArr[j].sortTs < targetArr[i].sortTs) {
        FlightEntry tmp = targetArr[i];
        targetArr[i] = targetArr[j];
        targetArr[j] = tmp;
      }
    }
  }

  for (int i = 0; i < targetCount; i++) {
    const FlightEntry &e = targetArr[i];
    Serial.printf("  %s %s %-10s %-9s kind=%d sched=%ld event=%ld\n", e.schedTime.c_str(), e.operatingFlight.c_str(), e.cityName.c_str(),
                  e.statusLabel.c_str(), e.kind, (long)e.sortTs, (long)e.eventTs);
  }
  Serial.printf("AirLabs %s: %d Fluege empfangen, %d angezeigt, Uhrzeit gueltig=%d\n", isDeparture ? "dep" : "arr", itemsTotal, targetCount, timeValid);
  lastApiStatus = "Live OK (" + cfg.iataCode + ")";
  return true;
}

// Normaler Abruf; bei moeglicherweise abgeschnittener Antwort ohne genug kommende Fluege folgt ein Zusatzabruf
// der haeufigsten Airlines. Ein Fehler beim Zusatzabruf behaelt die bereits geladenen Fluege.
bool fetchAirLabsPaged(bool isDeparture, FlightEntry *targetArr, int &targetCount) {
  int pageItems = 0;
  String top;
  if (!fetchAirLabsEndpoint(isDeparture, targetArr, targetCount, "", &pageItems, &top)) return false;
  if (pageItems >= API_FULL_PAGE_ITEMS && targetCount < MAX_FLIGHTS && top.length() > 0) {
    Serial.printf("AirLabs %s: nur %d kommende Fluege, Zusatzabruf Airlines %s\n", isDeparture ? "dep" : "arr", targetCount, top.c_str());
    if (!fetchAirLabsEndpoint(isDeparture, targetArr, targetCount, top)) lastApiStatus = "Live OK (" + cfg.iataCode + ")";
  }
  return true;
}

// Erkennt gestartete Abfluege ueber die Echtzeit-Flugdaten (/flights = Flugzeuge in der Luft).
// Der Flugplan meldet "scheduled", obwohl die Maschine laengst abgehoben hat.
struct SeenDeparture {
  String flight;
  time_t ts;
};
SeenDeparture seenDepartures[MAX_FLIGHTS];
int seenDepartureNext = 0;

void markAirborneDepartures() {
  String key = cfg.apiKey;
  key.trim();

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(10000);
  String url = "https://airlabs.co/api/v9/flights?dep_iata=" + cfg.iataCode + "&api_key=" + key + "&_fields=flight_iata,cs_flight_iata";
  if (!http.begin(client, url) || http.GET() != HTTP_CODE_OK) {
    Serial.println("AirLabs flights: Abruf fehlgeschlagen, Start-Erkennung uebersprungen");
    http.end();
    return;
  }

#if ARDUINOJSON_VERSION_MAJOR >= 7
  JsonDocument filter;
  JsonDocument doc;
#else
  StaticJsonDocument<128> filter;
  DynamicJsonDocument doc(8192);
#endif
  JsonObject fObj = filter["response"][0].to<JsonObject>();
  fObj["flight_iata"] = true;
  fObj["cs_flight_iata"] = true;
  WaitingStream body(http.getStream());
  DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    Serial.printf("AirLabs flights: JSON %s\n", err.c_str());
    return;
  }

  // Flugnummern der Maschinen in der Luft als ",LH123,AB45," ablegen
  String airborne = ",";
  for (JsonObject f : doc["response"].as<JsonArray>()) {
    const char *a = f["flight_iata"].as<const char *>();
    const char *b = f["cs_flight_iata"].as<const char *>();
    if (a && *a) airborne += String(a) + ",";
    if (b && *b) airborne += String(b) + ",";
  }

  const time_t now = time(nullptr);
  int marked = 0;
  for (int i = 0; i < depCount; i++) {
    FlightEntry &e = depFlights[i];
    if (e.kind != 0) continue;
    if (airborne.indexOf("," + e.operatingFlight + ",") < 0) {
      // Auch Codeshare-Nummern pruefen (allFlights = "LH1  OS2  LX3")
      bool hit = false;
      int start = 0;
      while (start < (int)e.allFlights.length() && !hit) {
        int sp = e.allFlights.indexOf(' ', start);
        String code = e.allFlights.substring(start, sp < 0 ? e.allFlights.length() : sp);
        if (code.length() > 0 && airborne.indexOf("," + code + ",") >= 0) hit = true;
        start = sp < 0 ? e.allFlights.length() : sp + 1;
      }
      if (!hit) continue;
    }

    // Erste Erkennung merken, damit die 5-Minuten-Anzeigedauer nicht bei jedem Abruf neu beginnt
    time_t ts = 0;
    for (int s = 0; s < MAX_FLIGHTS; s++) {
      if (seenDepartures[s].flight == e.operatingFlight && seenDepartures[s].ts > 0) ts = seenDepartures[s].ts;
    }
    if (ts == 0) {
      ts = (e.sortTs > 0 && now > e.sortTs + 900) ? e.sortTs + 900 : now;
      seenDepartures[seenDepartureNext] = {e.operatingFlight, ts};
      seenDepartureNext = (seenDepartureNext + 1) % MAX_FLIGHTS;
    }
    e.kind = 1;
    e.eventTs = ts;
    e.statusLabel = "DEPARTED";
    e.statusColor = COL_CYAN;
    marked++;
  }
  Serial.printf("AirLabs flights: %d Maschinen in der Luft, %d Abfluege als gestartet erkannt\n", (int)doc["response"].size(), marked);
}

// Entfernt Zusaetze wie "International"/"Airport" aus Flughafennamen ("Shanghai Pudong International" -> "SHANGHAI PUDONG").
static String sanitizeCityName(const char *raw) {
  String up;
  for (const char *p = raw; p && *p; p++) {
    unsigned char ch = (unsigned char)*p;
    if (ch >= 128) continue; // der 5x7-Font kennt nur ASCII
    up += (char)toupper(ch);
  }
  static const char *const GENERIC[] = {"AIRPORT", "INTERNATIONAL", "INTL", "INT'L", "REGIONAL", "MUNICIPAL", "DOMESTIC", "AIRFIELD"};
  String out;
  int start = 0;
  while (start < (int)up.length()) {
    int end = up.indexOf(' ', start);
    if (end < 0) end = up.length();
    String word = up.substring(start, end);
    bool generic = word.length() == 0;
    for (const char *g : GENERIC) {
      if (word == g) generic = true;
    }
    if (!generic) {
      if (out.length() > 0) out += ' ';
      out += word;
    }
    start = end + 1;
  }
  // Mehrere Woerter: meist ist nur die Stadt noetig ("Shanghai Pudong" -> "SHANGHAI"). Staedte aus zwei
  // Woertern ("Hong Kong", "Los Angeles", ...) behalten ihr zweites Wort.
  static const char *const TWO_WORD_PREFIX[] = {"HONG", "KUALA", "ABU", "LOS", "SAN", "SANTA", "NEW", "SAO", "RIO", "BUENOS", "TEL", "HO",
                                                "DAR", "ADDIS", "CAPE", "PORT", "ST", "SAINT", "EL", "LA", "LAS", "PUNTA", "SIEM", "PHNOM",
                                                "DA", "KOH", "CHIANG", "MEXICO", "PALMA", "GRAN", "SALT", "SOUTH", "NORTH", "WEST", "EAST"};
  int firstSpace = out.indexOf(' ');
  if (firstSpace > 0) {
    String first = out.substring(0, firstSpace);
    bool twoWord = false;
    for (const char *p : TWO_WORD_PREFIX) {
      if (first == p) twoWord = true;
    }
    int secondSpace = twoWord ? out.indexOf(' ', firstSpace + 1) : firstSpace;
    out = secondSpace > 0 ? out.substring(0, secondSpace) : out;
  }
  out.trim();
  if (out.length() > 24) out = out.substring(0, 24);
  return out;
}

static String airlabsGetBody(const String &url) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(8000);
  String body;
  if (http.begin(client, url) && http.GET() == HTTP_CODE_OK) body = http.getString();
  http.end();
  return body;
}

// Liefert das erste Objekt einer AirLabs-Antwort (mit oder ohne "response"-Huelle) in doc
static JsonObject firstResponseObject(JsonDocument &doc) {
  JsonArray arr = doc["response"].as<JsonArray>();
  if (arr.isNull()) arr = doc.as<JsonArray>();
  return arr[0];
}

// Stammdaten eines Flughafens (/airports). Der Free-Tarif liefert nur Name, Koordinaten und Laendercode.
static bool fetchAirportInfo(const String &code, String &city, String &name, String &countryCode, float &lat, float &lng) {
  String key = cfg.apiKey;
  key.trim();
  if (key.length() < 10) return false;
  String body = airlabsGetBody("https://airlabs.co/api/v9/airports?iata_code=" + code + "&api_key=" + key + "&_fields=city,name,country_code,lat,lng");
  if (body.length() == 0) return false;
#if ARDUINOJSON_VERSION_MAJOR >= 7
  JsonDocument doc;
#else
  DynamicJsonDocument doc(2048);
#endif
  if (deserializeJson(doc, body)) return false;
  JsonObject o = firstResponseObject(doc);
  if (o.isNull()) return false;
  city = String(o["city"] | "");
  name = String(o["name"] | "");
  countryCode = String(o["country_code"] | "");
  lat = o["lat"] | 0.0f;
  lng = o["lng"] | 0.0f;
  return true;
}

// Laender-Code (+ Koordinaten bei Laendern mit mehreren Zeitzonen) -> POSIX-TZ-String.
// AirLabs liefert im Free-Tarif weder Zeitzone noch UTC-Zeiten, nur Ortszeit-Texte.
struct CountryTz {
  const char *cc;
  const char *posix;
};
#define TZ_EU_CET "CET-1CEST,M3.5.0,M10.5.0/3"
#define TZ_EU_EET "EET-2EEST,M3.5.0/3,M10.5.0/4"
const CountryTz COUNTRY_TZ[] = {
    {"DE", TZ_EU_CET}, {"FR", TZ_EU_CET}, {"ES", TZ_EU_CET}, {"IT", TZ_EU_CET}, {"NL", TZ_EU_CET}, {"BE", TZ_EU_CET}, {"AT", TZ_EU_CET},
    {"CH", TZ_EU_CET}, {"LI", TZ_EU_CET}, {"SE", TZ_EU_CET}, {"NO", TZ_EU_CET}, {"DK", TZ_EU_CET}, {"CZ", TZ_EU_CET}, {"SK", TZ_EU_CET},
    {"PL", TZ_EU_CET}, {"HU", TZ_EU_CET}, {"RS", TZ_EU_CET}, {"HR", TZ_EU_CET}, {"SI", TZ_EU_CET}, {"BA", TZ_EU_CET}, {"MK", TZ_EU_CET},
    {"AL", TZ_EU_CET}, {"ME", TZ_EU_CET}, {"XK", TZ_EU_CET}, {"LU", TZ_EU_CET}, {"MT", TZ_EU_CET}, {"MC", TZ_EU_CET}, {"AD", TZ_EU_CET},
    {"SM", TZ_EU_CET}, {"VA", TZ_EU_CET}, {"DZ", "CET-1"}, {"TN", "CET-1"},
    {"GB", "GMT0BST,M3.5.0/1,M10.5.0"}, {"IE", "GMT0IST,M3.5.0/1,M10.5.0"}, {"PT", "WET0WEST,M3.5.0/1,M10.5.0"}, {"IS", "GMT0"},
    {"GR", TZ_EU_EET}, {"FI", TZ_EU_EET}, {"UA", TZ_EU_EET}, {"RO", TZ_EU_EET}, {"BG", TZ_EU_EET}, {"LV", TZ_EU_EET}, {"LT", TZ_EU_EET},
    {"EE", TZ_EU_EET}, {"CY", TZ_EU_EET}, {"MD", TZ_EU_EET}, {"LY", "EET-2"}, {"EG", "EET-2EEST,M4.5.5/0,M10.5.4/24"},
    {"TR", "<+03>-3"}, {"BY", "<+03>-3"}, {"SA", "<+03>-3"}, {"KW", "<+03>-3"}, {"QA", "<+03>-3"}, {"BH", "<+03>-3"}, {"IQ", "<+03>-3"},
    {"JO", "<+03>-3"}, {"SY", "<+03>-3"}, {"YE", "<+03>-3"}, {"IL", "IST-2IDT,M3.4.4/26,M10.5.0"}, {"LB", "EET-2EEST,M3.5.0/0,M10.5.0/0"},
    {"IR", "<+0330>-3:30"}, {"AE", "<+04>-4"}, {"OM", "<+04>-4"}, {"AZ", "<+04>-4"}, {"GE", "<+04>-4"}, {"AM", "<+04>-4"},
    {"MU", "<+04>-4"}, {"SC", "<+04>-4"}, {"RE", "<+04>-4"}, {"AF", "<+0430>-4:30"}, {"UZ", "<+05>-5"}, {"TJ", "<+05>-5"},
    {"TM", "<+05>-5"}, {"KZ", "<+05>-5"}, {"MV", "<+05>-5"}, {"PK", "PKT-5"}, {"IN", "IST-5:30"}, {"LK", "<+0530>-5:30"},
    {"NP", "<+0545>-5:45"}, {"BD", "<+06>-6"}, {"BT", "<+06>-6"}, {"KG", "<+06>-6"}, {"MM", "<+0630>-6:30"}, {"TH", "<+07>-7"},
    {"VN", "<+07>-7"}, {"KH", "<+07>-7"}, {"LA", "<+07>-7"}, {"MY", "<+08>-8"}, {"SG", "<+08>-8"}, {"BN", "<+08>-8"},
    {"MN", "<+08>-8"}, {"CN", "CST-8"}, {"TW", "CST-8"}, {"MO", "CST-8"}, {"HK", "HKT-8"}, {"PH", "PST-8"},
    {"KR", "KST-9"}, {"KP", "KST-9"}, {"JP", "JST-9"}, {"GU", "ChST-10"}, {"PG", "<+10>-10"}, {"NZ", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"FJ", "<+12>-12"}, {"ZA", "SAST-2"}, {"LS", "SAST-2"}, {"SZ", "SAST-2"}, {"KE", "EAT-3"}, {"ET", "EAT-3"}, {"TZ", "EAT-3"},
    {"UG", "EAT-3"}, {"SO", "EAT-3"}, {"DJ", "EAT-3"}, {"ER", "EAT-3"}, {"MG", "EAT-3"}, {"RW", "CAT-2"}, {"BI", "CAT-2"},
    {"ZW", "CAT-2"}, {"ZM", "CAT-2"}, {"MW", "CAT-2"}, {"MZ", "CAT-2"}, {"BW", "CAT-2"}, {"NA", "CAT-2"}, {"SD", "CAT-2"},
    {"SS", "CAT-2"}, {"NG", "WAT-1"}, {"CM", "WAT-1"}, {"AO", "WAT-1"}, {"BJ", "WAT-1"}, {"NE", "WAT-1"}, {"GA", "WAT-1"},
    {"CG", "WAT-1"}, {"MA", "<+01>-1"}, {"GH", "GMT0"}, {"SN", "GMT0"}, {"ML", "GMT0"}, {"CI", "GMT0"}, {"BF", "GMT0"},
    {"GM", "GMT0"}, {"GN", "GMT0"}, {"SL", "GMT0"}, {"LR", "GMT0"}, {"TG", "GMT0"}, {"MR", "GMT0"}, {"CV", "<-01>1"},
    {"CU", "CST5CDT,M3.2.0/0,M11.1.0/1"}, {"PA", "EST5"}, {"JM", "EST5"}, {"KY", "EST5"}, {"BS", "EST5EDT,M3.2.0,M11.1.0"},
    {"HT", "EST5EDT,M3.2.0,M11.1.0"}, {"DO", "AST4"}, {"PR", "AST4"}, {"BB", "AST4"}, {"TT", "AST4"}, {"CR", "CST6"},
    {"GT", "CST6"}, {"SV", "CST6"}, {"HN", "CST6"}, {"NI", "CST6"}, {"BZ", "CST6"}, {"CO", "<-05>5"}, {"PE", "<-05>5"},
    {"EC", "<-05>5"}, {"VE", "<-04>4"}, {"BO", "<-04>4"}, {"CL", "<-04>4<-03>,M9.1.6/24,M4.1.6/24"}, {"AR", "<-03>3"},
    {"UY", "<-03>3"}, {"PY", "<-03>3"}};

// Ermittelt den POSIX-TZ-String eines Flughafens; Laender mit mehreren Zeitzonen (US, CA, MX, BR, AU, ID, RU)
// werden grob ueber die Koordinaten aufgeteilt, unbekannte Laender ueber den Laengengrad (lng/15).
static String posixForAirport(const String &cc, float lat, float lng) {
  if (cc == "US") {
    if (lat < 25 && lng < -150) return "HST10";
    if (lat > 50 && lng < -130) return "AKST9AKDT,M3.2.0,M11.1.0";
    if (lat > 31 && lat < 37 && lng > -115 && lng < -109) return "MST7"; // Arizona ohne Sommerzeit
    if (lng < -114.5) return "PST8PDT,M3.2.0,M11.1.0";
    if (lng < -102.5) return "MST7MDT,M3.2.0,M11.1.0";
    if (lng < -86.5) return "CST6CDT,M3.2.0,M11.1.0";
    return "EST5EDT,M3.2.0,M11.1.0";
  }
  if (cc == "CA") {
    if (lng < -120) return "PST8PDT,M3.2.0,M11.1.0";
    if (lng < -102) return "MST7MDT,M3.2.0,M11.1.0";
    if (lng < -90) return "CST6CDT,M3.2.0,M11.1.0";
    if (lng < -63) return "EST5EDT,M3.2.0,M11.1.0";
    return "AST4ADT,M3.2.0,M11.1.0";
  }
  if (cc == "MX") {
    if (lat > 30 && lng < -114) return "PST8PDT,M3.2.0,M11.1.0";
    if (lng > -88.5) return "EST5";
    return "CST6";
  }
  if (cc == "BR") return lng < -66 ? "<-05>5" : (lng < -57 ? "<-04>4" : "<-03>3");
  if (cc == "AU") {
    if (lng < 129) return "AWST-8";
    if (lat > -20 && lng < 138) return "ACST-9:30";
    if (lng < 141) return "ACST-9:30ACDT,M10.1.0,M4.1.0/3";
    return lat > -29 ? "AEST-10" : "AEST-10AEDT,M10.1.0,M4.1.0/3";
  }
  if (cc == "ID") return lng < 114.5 ? "WIB-7" : (lng < 125 ? "WITA-8" : "WIT-9");
  for (const CountryTz &c : COUNTRY_TZ) {
    if (cc == c.cc) return c.posix;
  }
  int off = (int)floorf(lng / 15.0f + 0.5f);
  char buf[16];
  snprintf(buf, sizeof(buf), "<%+03d>%d", off, -off);
  return String(buf);
}

// Stellt die Zeitzone auf die des angezeigten Flughafens um. AirLabs liefert nur Ortszeit-Texte
// (ohne Unix-/UTC-Zeitangaben), deshalb muss die Zeitzone des Boards zum Flughafen passen:
// sonst stimmen Uhrzeit sowie Start-/Landezeit-Regeln nicht (z.B. BKK bei CET: 6 h Versatz).
void ensureAirportTimezone() {
  if (cfg.tzIata == cfg.iataCode) return;
  String city, name, countryCode;
  float lat = 0, lng = 0;
  if (!fetchAirportInfo(cfg.iataCode, city, name, countryCode, lat, lng)) return; // naechster Abruf versucht es erneut
  const String posix = posixForAirport(countryCode, lat, lng);
  cfg.timezone = posix;
  cfg.tzIata = cfg.iataCode;
  setenv("TZ", posix.c_str(), 1);
  tzset();
  prefs.begin("airport_cfg", false);
  prefs.putString("tz", cfg.timezone);
  prefs.putString("tz_iata", cfg.tzIata);
  prefs.end();
  Serial.printf("Zeitzone fuer %s (%s, %.2f/%.2f): %s\n", cfg.iataCode.c_str(), countryCode.c_str(), lat, lng, posix.c_str());
}

// Home Airport -> Zeitzone des Standorts (fuer den Zeitplan). Nutzt nach Moeglichkeit die bereits
// bekannte Zeitzone des angezeigten Flughafens, sonst eine einmalige /airports-Abfrage.
void ensureHomeTimezone() {
  if (cfg.homeIata.length() != 3 || cfg.homeTzIata == cfg.homeIata) return;
  if (cfg.homeIata == cfg.iataCode && cfg.tzIata == cfg.iataCode) {
    cfg.homeTz = cfg.timezone;
  } else {
    String city, name, countryCode;
    float lat = 0, lng = 0;
    if (!fetchAirportInfo(cfg.homeIata, city, name, countryCode, lat, lng)) return; // spaeter erneut versuchen
    cfg.homeTz = posixForAirport(countryCode, lat, lng);
  }
  cfg.homeTzIata = cfg.homeIata;
  saveConfig();
  Serial.printf("Home Airport %s: Zeitzone %s\n", cfg.homeIata.c_str(), cfg.homeTz.c_str());
}

// Lokale Zeit am Standort des Displays (Home Airport; ohne Home Airport die Zeitzone des Boards)
static bool homeLocalTime(struct tm &t) {
  const time_t now = time(nullptr);
  if (now < 1700000000) return false; // NTP noch nicht synchron
  const bool useHome = cfg.homeIata.length() == 3 && cfg.homeTzIata == cfg.homeIata && cfg.homeTz.length() > 0 && cfg.homeTz != cfg.timezone;
  if (!useHome) {
    localtime_r(&now, &t);
    return true;
  }
  setenv("TZ", cfg.homeTz.c_str(), 1);
  tzset();
  localtime_r(&now, &t);
  setenv("TZ", cfg.timezone.c_str(), 1);
  tzset();
  return true;
}

// true, wenn das Display laut Zeitplan leuchten soll. Ohne gueltige Uhrzeit bleibt es an.
bool scheduleAllowsDisplay() {
  if (!cfg.scheduleEnabled || apModeActive) return true;
  struct tm t;
  if (!homeLocalTime(t)) return true;
  const int wd = (t.tm_wday + 6) % 7; // Montag = 0
  const int minute = t.tm_hour * 60 + t.tm_min;
  const DaySchedule &today = cfg.schedule[wd];
  const DaySchedule &yesterday = cfg.schedule[(wd + 6) % 7];
  if (today.enabled) {
    if (today.onMin < today.offMin ? (minute >= today.onMin && minute < today.offMin) : (minute >= today.onMin)) return true;
  }
  // Zeitfenster von gestern, das ueber Mitternacht laeuft
  return yesterday.enabled && yesterday.offMin <= yesterday.onMin && minute < yesterday.offMin;
}

// Holt die Klarnamen der in resolveCityName() vorgemerkten Flughaefen und speichert sie im NVM.
// Laeuft erst nach den Flugplan-Abrufen, damit nie zwei TLS-Verbindungen gleichzeitig offen sind.

void resolvePendingCities() {
  if (pendingCityCount == 0) return;
  String key = cfg.apiKey;
  key.trim();
  String codes[MAX_PENDING_CITIES];
  const int n = pendingCityCount;
  for (int i = 0; i < n; i++) codes[i] = pendingCities[i];
  pendingCityCount = 0;
  if (key.length() < 10) return;

  for (int i = 0; i < n; i++) {
    String name;
    String city, fullName, countryCode;
    float lat = 0, lng = 0;
    if (fetchAirportInfo(codes[i], city, fullName, countryCode, lat, lng)) {
      name = sanitizeCityName(city.c_str());
      if (name.length() < 2) name = sanitizeCityName(fullName.c_str()); // Free-Tarif liefert nur den Flughafennamen
    }
    if (name.length() >= 2) {
      Preferences cityPrefs;
      if (cityPrefs.begin("airport_city_v3", false)) {
        cityPrefs.putString(codes[i].c_str(), name);
        cityPrefs.end();
      }
      // Bereits geladene Eintraege sofort aktualisieren
      for (int j = 0; j < depCount; j++) if (depFlights[j].cityName == codes[i]) depFlights[j].cityName = name;
      for (int j = 0; j < arrCount; j++) if (arrFlights[j].cityName == codes[i]) arrFlights[j].cityName = name;
      Serial.printf("Flughafen %s -> %s (gespeichert)\n", codes[i].c_str(), name.c_str());
    } else if (failedCityCount < MAX_FAILED_CITIES) {
      failedCities[failedCityCount++] = codes[i];
      Serial.printf("Flughafen %s: kein Name gefunden\n", codes[i].c_str());
    }
  }
}

void updateAllFlightData() {
  if (!displayOn) return; // Display ist laut Zeitplan aus: keine API-Anfragen
  if (WiFi.status() != WL_CONNECTED) {
    if (!isLiveApiData) loadDemoData();
    return;
  }

  // Ohne synchronisierte Uhr greifen die Zeitregeln nicht -> kurz auf NTP warten
  for (int i = 0; i < 50 && !isTimeValid(); i++) delay(200);
  if (!isTimeValid()) Serial.println("API: Uhrzeit nicht synchronisiert, Zeitfilter inaktiv");
  ensureAirportTimezone();

  // Direkt nach dem WLAN-Start schlagen TLS-Verbindungen gelegentlich fehl -> bis zu 3 Versuche je Abruf
  bool okDep = false;
  bool okArr = false;
  for (int attempt = 1; attempt <= 3 && !(okDep && okArr); attempt++) {
    if (attempt > 1) {
      Serial.printf("API: Wiederholung %d (Abflug ok=%d, Ankunft ok=%d)\n", attempt, okDep, okArr);
      delay(2000);
    }
    if (!okDep) okDep = fetchAirLabsPaged(true, depFlights, depCount);
    if (!okArr) okArr = fetchAirLabsPaged(false, arrFlights, arrCount);
  }

  if (okDep) markAirborneDepartures();
  if (okDep || okArr) resolvePendingCities();

  if (okDep && okArr) {
    isLiveApiData = true;
    lastApiStatus = "Live OK (" + cfg.iataCode + ")";
  } else {
    if (okDep != okArr) lastApiStatus = String(okDep ? "Ankunft: " : "Abflug: ") + lastApiStatus;
    // Bei kurzzeitigem Fehler bleiben bereits geladene Live-Daten stehen
    if (!isLiveApiData) loadDemoData();
  }
  Serial.printf("API: %s | live=%d | dep=%d arr=%d | Kontingent verbleibend %d/%d, Key bis %s | Heap frei %u\n", lastApiStatus.c_str(), isLiveApiData, depCount, arrCount,
                apiQuotaUsed, apiQuotaLimit, apiKeyExpiry.c_str(), ESP.getFreeHeap());
}

// ============================================================================
// 9. PIXEL-ART ICONS & LED-MATRIX RENDERING (256x128 & 256x64)
// ============================================================================
void drawPlaneIcon(int x, int y, bool takeoff, uint16_t color) {
  // Runway-Linie unten
  gfx->drawFastHLine(x, y + 11, 13, color);
  if (takeoff) {
    // Steigendes Flugzeug
    gfx->drawLine(x + 2, y + 8, x + 11, y + 4, color);
    gfx->drawLine(x + 2, y + 9, x + 12, y + 5, color);
    gfx->drawLine(x + 5, y + 2, x + 8, y + 6, color);
    gfx->drawLine(x + 1, y + 6, x + 3, y + 8, color);
  } else {
    // Sinkendes Flugzeug
    gfx->drawLine(x + 2, y + 5, x + 11, y + 9, color);
    gfx->drawLine(x + 2, y + 6, x + 12, y + 10, color);
    gfx->drawLine(x + 6, y + 2, x + 8, y + 7, color);
    gfx->drawLine(x + 1, y + 3, x + 3, y + 6, color);
  }
}

// Trennpunkt zwischen Flugnummern (Zeichen 0x07 ist in der GFX-Standardschrift ein Punkt)
#define FLIGHT_DOT_STR "\x07"

// "LH2071 . OS7241 . LX3611": operierende Airline zuerst, danach die Codeshare-Nummern
String flightMarqueeText(const FlightEntry &f) {
  String out = f.operatingFlight;
  int start = 0;
  const int len = f.allFlights.length();
  while (start < len) {
    while (start < len && f.allFlights[start] == ' ') start++;
    int end = start;
    while (end < len && f.allFlights[end] != ' ') end++;
    if (end > start) {
      String code = f.allFlights.substring(start, end);
      if (code != f.operatingFlight) out += FLIGHT_DOT_STR + code;
    }
    start = end;
  }
  return out;
}

// Laufende Textfelder der aktuellen Seite: beim Scrollen werden nur diese neu gezeichnet,
// ein komplettes Neuzeichnen alle 90 ms laesst die Matrix sichtbar flackern (kein Double-Buffering)
struct AnimCell {
  int x, y, maxW;
  String text;
  uint16_t color;
  bool pauseAndReveal;
  const char *loopGap;
};
#define MAX_ANIM_CELLS 14
AnimCell animCells[MAX_ANIM_CELLS];
int animCellCount = 0;
bool replayingAnimCells = false;

// Slide-Animationszellen fuer Codeshare-Nummern (separates Array, da State animFrame-basiert ist)
struct CodeshareAnimCell {
  int x, y, maxW;
  String tokens[6]; // operierender Carrier zuerst, dann Codeshare-Partner
  int tokenCount;
  uint16_t color;
};
#define MAX_CS_ANIM_CELLS 7
CodeshareAnimCell csAnimCells[MAX_CS_ANIM_CELLS];
int csAnimCellCount = 0;

// Offscreen-Puffer fuer eine Textzelle: die Zelle wird fertig gerendert und in einem Zug auf das
// Panel kopiert. Ohne Double-Buffering wuerde ein vorheriges Loeschen sichtbar flackern.
#define CELL_CANVAS_W 82
GFXcanvas16 cellCanvas(CELL_CANVAS_W, 8);

static void blitCell(int x, int y, int w) {
  if (w > CELL_CANVAS_W) w = CELL_CANVAS_W;
  const uint16_t *buf = cellCanvas.getBuffer();
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < w; c++) {
      gfx->drawPixel(x + c, y + r, buf[r * CELL_CANVAS_W + c]);
    }
  }
}

// Zeichnet Text innerhalb einer festen Pixelbox mit optionalem Scroll-Effekt
void drawClippedCellText(int x, int y, int maxW, const String &text, uint16_t color, bool pauseAndReveal, const char *loopGap = "   ") {
  int charW = 6; // Standard Adafruit GFX 5x7 Font = 6px pro Zeichen
  int textPx = text.length() * charW;

  if (textPx <= maxW) {
    gfx->setTextColor(color);
    gfx->setCursor(x, y);
    gfx->print(text);
    return;
  }

  animNeeded = true;
  if (!replayingAnimCells && animCellCount < MAX_ANIM_CELLS) {
    animCells[animCellCount++] = {x, y, maxW, text, color, pauseAndReveal, loopGap};
  }
  int offsetPx = 0;
  String loopStr = text + loopGap;
  if (pauseAndReveal) {
    // Erst kurz statisch anzeigen, dann sanft bis zum Ende scrollen (z.B. PALMA DE MALLORCA)
    int overflow = textPx - maxW + 4;
    int cycle = animFrame % (overflow + 55);
    if (cycle < 25) {
      offsetPx = 0;
    } else if (cycle < 25 + overflow) {
      offsetPx = cycle - 25;
    } else {
      offsetPx = overflow;
    }
  } else {
    // Endlos-Laufschrift fuer Codeshare-Flugnummern
    int loopW = (int)loopStr.length() * charW;
    offsetPx = animFrame % loopW;
  }

  // Pixelgenaues Clipping auf Spaltenbreite maxW
  cellCanvas.fillScreen(COL_BG);
  int startChar = offsetPx / charW;
  int subPixelShift = offsetPx % charW;
  int visibleChars = (maxW / charW) + 2;

  for (int i = 0; i < visibleChars; i++) {
    int idx = startChar + i;
    char c = ' ';
    if (pauseAndReveal) {
      if (idx >= 0 && idx < (int)text.length()) c = text[idx];
    } else {
      c = loopStr[idx % loopStr.length()];
    }
    int drawX = (i * charW) - subPixelShift;
    cellCanvas.drawChar(drawX, 0, c, color, COL_BG, 1); // Canvas/Blit schneiden pixelgenau ab
  }
  blitCell(x, y, maxW);
}

// --- Codeshare-Marquee-Animation -------------------------------------------------

// Zeichnet eine Flugnummer mit 2x2-Punkt ab xStart (Canvas-Koordinaten). Der Canvas schneidet pixelgenau
// ab, Zeichen laufen also Pixel fuer Pixel rein und raus statt komplett zu erscheinen/verschwinden.
static void drawCodeshareToken(int xStart, const String &s, uint16_t color) {
  const int charW = 6;
  for (int i = 0; i < (int)s.length(); i++) {
    cellCanvas.drawChar(xStart + i * charW, 0, s[i], color, COL_BG, 1);
  }
  cellCanvas.fillRect(xStart + (int)s.length() * charW + 2, 2, 2, 2, color); // 3 px Abstand zu beiden Seiten
}

// Zeichnet eine Codeshare-Animationszelle neu (wird sowohl aus drawBoard als auch
// aus renderAnimCellsOnly aufgerufen, damit nur diese Spalte neu gezeichnet wird).
// Ablauf: operierender Flug statisch, dann laufen alle Codeshare-Nummern (jeweils mit Punkt)
// nach links durch, zum Schluss kommt der operierende Flug wieder rein.
void drawCodeshareAnimCell(const CodeshareAnimCell &cell) {
  const int charW = 6;
  const int gap = 7; // Platz hinter der Flugnummer: 3 px Luft + 2 px Punkt + 3 px Luft (Zeichenbreite 6 enthaelt 1 px Luft)

  // Der erste Abschnitt ist mindestens so breit wie die Zelle: bei kurzen Hauptfluegen ist im
  // Ruhezustand nichts vom naechsten Codeshare zu sehen, er laeuft erst beim Scrollen von rechts ein.
  auto segmentWidth = [&](int k) {
    int w = (int)cell.tokens[k].length() * charW + gap;
    return (k == 0 && w < cell.maxW) ? cell.maxW : w;
  };

  int totalDist = 0; // Scroll-Strecke, bis der operierende Flug wieder bei x=0 steht
  for (int k = 0; k < cell.tokenCount; k++) totalDist += segmentWidth(k);
  if (cell.tokenCount < 2) totalDist = 0;

  const int scrollFrames = (totalDist + CS_SCROLL_PX_PER_FRAME - 1) / CS_SCROLL_PX_PER_FRAME;
  const int cycleLen = CS_PAUSE_FRAMES + scrollFrames;
  const int frame = (int)(animFrame % (uint32_t)cycleLen);
  int offsetPx = 0;
  if (frame >= CS_PAUSE_FRAMES) {
    offsetPx = (frame - CS_PAUSE_FRAMES + 1) * CS_SCROLL_PX_PER_FRAME;
    if (offsetPx > totalDist) offsetPx = totalDist;
  }

  cellCanvas.fillScreen(COL_BG);
  cellCanvas.setTextWrap(false);

  // Streifen: Operating, Codeshare 1..n, danach nochmals Operating (nahtloser Uebergang in die Pause)
  int x = -offsetPx;
  for (int k = 0; k <= cell.tokenCount && x < cell.maxW; k++) {
    const String &t = cell.tokens[k % cell.tokenCount];
    const int w = (int)t.length() * charW;
    if (x + w + 2 > 0) drawCodeshareToken(x, t, cell.color);
    x += (k < cell.tokenCount) ? segmentWidth(k) : w + gap;
  }
  blitCell(cell.x, cell.y, cell.maxW);
}

// Wird aus drawBoard heraus aufgerufen; baut Token-Liste auf und registriert die Zelle.
void drawCodeshareAnim(int x, int y, int maxW, const FlightEntry &f, uint16_t color) {
  animNeeded = true;

  CodeshareAnimCell cell;
  cell.x = x; cell.y = y; cell.maxW = maxW; cell.color = color;
  cell.tokenCount = 0;

  // Operierender Carrier immer an erster Stelle
  cell.tokens[cell.tokenCount++] = f.operatingFlight;

  // Restliche Nummern aus allFlights (leerzeichengetrennt) hinzufuegen
  int start = 0;
  const String &af = f.allFlights;
  while (start < (int)af.length() && cell.tokenCount < 6) {
    while (start < (int)af.length() && af[start] == ' ') start++;
    int end = start;
    while (end < (int)af.length() && af[end] != ' ') end++;
    if (end > start) {
      String code = af.substring(start, end);
      if (code != f.operatingFlight) {
        cell.tokens[cell.tokenCount++] = code;
      }
    }
    start = end;
  }

  // Zelle registrieren (nicht im Replay-Modus, um Doppeleintrag zu vermeiden)
  if (!replayingAnimCells && csAnimCellCount < MAX_CS_ANIM_CELLS) {
    csAnimCells[csAnimCellCount++] = cell;
  }

  drawCodeshareAnimCell(cell);
}

// ---------------------------------------------------------------------------------

// Zeichnet nur die laufenden Felder neu (naechster Scroll-Schritt), der Rest des Bildes bleibt stehen
void renderAnimCellsOnly() {
  if (!gfx) return;
  replayingAnimCells = true;
  for (int i = 0; i < animCellCount; i++) {
    const AnimCell &c = animCells[i];
    drawClippedCellText(c.x, c.y, c.maxW, c.text, c.color, c.pauseAndReveal, c.loopGap);
  }
  // Codeshare-Slide-Zellen separat aktualisieren
  for (int i = 0; i < csAnimCellCount; i++) {
    drawCodeshareAnimCell(csAnimCells[i]);
  }
  replayingAnimCells = false;
}

void drawBoard() {
  // Info-/Setup-Schirm sind selten: dort komplett loeschen. Die Flugtafel loescht dagegen nur
  // zeilenweise direkt vor dem Zeichnen, damit nie das ganze Bild schwarz ist.
  if (apModeActive || millis() < infoUntilMs) gfx->fillScreen(COL_BG);
  gfx->setTextWrap(false);
  gfx->setTextSize(1);
  animNeeded = false;
  animCellCount = 0;
  csAnimCellCount = 0;

  // --------------------------------------------------------------------------
  // 1. KOPFZEILE (0..18 px): Icon + Title | Uhrzeit (mittig) | IATA + Status-Dot
  // --------------------------------------------------------------------------
  gfx->fillRect(0, 0, BOARD_SCREEN_W, 18, COL_HEADER_BG);
  gfx->drawFastHLine(0, 18, BOARD_SCREEN_W, COL_AMBER);

  // Auf dem Infoschirm "CONNECTED" immer das startende Flugzeug zeigen
  drawPlaneIcon(3, 3, showDepartures || (!apModeActive && millis() < infoUntilMs), COL_AMBER);

  gfx->setTextColor(COL_AMBER);
  gfx->setCursor(20, 5);
  gfx->print(apModeActive ? "WIFI SETUP" : (millis() < infoUntilMs ? "CONNECTED" : (showDepartures ? "DEPARTURES" : "ARRIVALS")));

  // Uhrzeit exakt mittig zwischen Titel und Airport-Kenner (im Setup-Modus --:--)
  String clockStr = apModeActive ? "--:--" : getCurrentClockHHMM();
  gfx->setTextColor(COL_AMBER);
  gfx->setCursor(134, 5);
  gfx->print(clockStr);

  // Airport-Kenner Badge (rechts)
  int badgeX = 222;
  gfx->fillRect(badgeX, 3, 22, 12, COL_AMBER);
  gfx->setTextColor(COL_BG);
  gfx->setCursor(badgeX + 2, 5);
  gfx->print(cfg.iataCode);

  // Status-Punkt neben Airport-Kenner (Gruen = Live, Bernstein = Setup, Dim = Demo)
  uint16_t dotCol = apModeActive ? COL_AMBER : (isLiveApiData ? COL_GREEN : COL_DIM);
  gfx->fillCircle(249, 9, 3, dotCol);

  // Infoschirm direkt nach dem Verbinden: zeigt, unter welcher Adresse die Einstellungen erreichbar sind
  if (!apModeActive && millis() < infoUntilMs) {
    const bool tall = cfg.matrixHeight >= 128;
    const int lineH = tall ? 18 : 11;
    int y = tall ? 26 : 22;
    const int valX = 44;
    String ip = WiFi.localIP().toString();
    const char *labels[5] = {"WIFI", "IP", "WEB", "API", "QUOTA"};
    String quota = apiQuotaUsed >= 0 && apiQuotaLimit > 0
                       ? String(apiQuotaUsed) + " / " + String(apiQuotaLimit) + " LEFT" +
                             (apiKeyExpiry.length() > 0 ? "  KEY ENDS " + apiKeyExpiry : String(""))
                       : String("UNKNOWN");
    String values[5] = {cfg.wifiSsid, ip, "http://" + ip, lastApiStatus, quota};
    uint16_t quotaCol = (apiQuotaLimit > 0 && apiQuotaUsed >= 0 && apiQuotaUsed <= apiQuotaLimit / 10) ? COL_RED : COL_DIM;
    uint16_t colors[5] = {COL_CYAN, COL_GREEN, COL_GREEN, isLiveApiData ? COL_GREEN : COL_RED, quotaCol};
    for (int i = 0; i < 5; i++) {
      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, y);
      gfx->print(labels[i]);
      gfx->setTextColor(colors[i]);
      gfx->setCursor(valX, y);
      gfx->print(values[i].substring(0, (BOARD_SCREEN_W - valX) / 6));
      y += lineH;
    }
    return;
  }

  // Falls WLAN noch nicht konfiguriert ist: Hinweis im gleichen Tafel-Layout anzeigen
  if (apModeActive) {
    if (cfg.matrixHeight >= 128) {
      gfx->fillRect(0, 19, BOARD_SCREEN_W, 10, COL_HEADER_BG);
      gfx->drawFastHLine(0, 29, BOARD_SCREEN_W, COL_LINE);
      gfx->setTextColor(COL_DIM);
      gfx->setCursor(4, 21);
      gfx->print("STATUS");
      gfx->setCursor(78, 21);
      gfx->print("CONNECTION INFO");

      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, 38);
      gfx->print("SETUP");
      gfx->setTextColor(COL_WHITE);
      gfx->setCursor(52, 38);
      gfx->print("Please join WiFi & open website");
      gfx->drawFastHLine(0, 51, BOARD_SCREEN_W, COL_LINE);

      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, 58);
      gfx->print("WIFI");
      gfx->setTextColor(COL_CYAN);
      gfx->setCursor(52, 58);
      gfx->print(AP_SSID);
      gfx->setTextColor(COL_GREEN);
      gfx->setCursor(52 + (int)strlen(AP_SSID) * 6 + 12, 58);
      gfx->print(apIpStr);
      gfx->drawFastHLine(0, 71, BOARD_SCREEN_W, COL_LINE);

      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, 78);
      gfx->print("WEB");
      gfx->setTextColor(COL_GREEN);
      gfx->setCursor(52, 78);
      gfx->print("http://" + apIpStr);
      gfx->drawFastHLine(0, 91, BOARD_SCREEN_W, COL_LINE);

      gfx->setTextColor(COL_DIM);
      gfx->setCursor(4, 100);
      gfx->print("Open URL in browser for WiFi settings");
    } else {
      // Kompakte 3-Zeilen-Ansicht fuer 256x64
      gfx->setTextColor(COL_WHITE);
      gfx->setCursor(4, 23);
      gfx->print("Please join WiFi for settings");
      gfx->drawFastHLine(0, 34, BOARD_SCREEN_W, COL_LINE);

      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, 38);
      gfx->print("WIFI");
      gfx->setTextColor(COL_CYAN);
      gfx->setCursor(40, 38);
      gfx->print(AP_SSID);
      gfx->setTextColor(COL_GREEN);
      gfx->setCursor(40 + (int)strlen(AP_SSID) * 6 + 12, 38);
      gfx->print(apIpStr);
      gfx->drawFastHLine(0, 49, BOARD_SCREEN_W, COL_LINE);

      gfx->setTextColor(COL_AMBER);
      gfx->setCursor(4, 53);
      gfx->print("URL");
      gfx->setTextColor(COL_GREEN);
      gfx->setCursor(40, 53);
      gfx->print("http://" + apIpStr);
    }
    return;
  }

  // --------------------------------------------------------------------------
  // 2. SPALTENKOEPFE (nur bei 256x128 Hoehe sichtbar)
  //    Kopf-X: TIME=5, FLIGHT=38, DEST=86 (wie die Staedte) / FROM=107 (mittig zwischen FLIGHT und BELT), GATE=165 / BELT=164, STATUS=214
  // --------------------------------------------------------------------------
  int startY = 20;
  int rowHeight = 15;
  int maxRows = 3;

  if (cfg.matrixHeight >= 128) {
    gfx->fillRect(0, 19, BOARD_SCREEN_W, 10, COL_HEADER_BG);
    gfx->drawFastHLine(0, 29, BOARD_SCREEN_W, COL_LINE);
    gfx->setTextColor(COL_DIM);
    // Koepfe mittig ueber ihren Werten: Uhrzeit (x=2..31), Flugnummer inkl. Codeshare-Punkt (x=36..75),
    // DEST/FROM mittig zwischen FLIGHT und GATE/BELT; GATE/BELT und STATUS wie die Werte darunter
    gfx->setCursor(5, 21);
    gfx->print("TIME");
    gfx->setCursor(38, 21);
    gfx->print("FLIGHT");
    gfx->setCursor(showDepartures ? 86 : 107, 21);
    gfx->print(showDepartures ? "DESTINATION" : "FROM");
    gfx->setCursor(showDepartures ? 165 : 164, 21);
    gfx->print(showDepartures ? "GATE" : "BELT");
    gfx->setCursor(214, 21);
    gfx->print("STATUS");
    startY = 31;
    rowHeight = 14;
    maxRows = 7;
  }

  // Luecke zwischen Spaltenkopf/Kopfzeile und erster Flugzeile (Y=30 bei 128 px, Y=19 bei 64 px)
  {
    const int gapY = cfg.matrixHeight >= 128 ? 30 : 19;
    if (startY > gapY) gfx->fillRect(0, gapY, BOARD_SCREEN_W, startY - gapY, COL_BG);
  }

  // --------------------------------------------------------------------------
  // 3. FLUGZEILEN RENDERN
  // --------------------------------------------------------------------------
  FlightEntry *list = showDepartures ? depFlights : arrFlights;
  int count = showDepartures ? depCount : arrCount;

  if (count == 0) {
    gfx->fillRect(0, startY, BOARD_SCREEN_W, cfg.matrixHeight - startY, COL_BG);
    gfx->setTextColor(COL_DIM);
    gfx->setCursor(64, startY + 14);
    gfx->print("NO FLIGHTS SCHEDULED");
    return;
  }

  // Abgelaufene Fluege (Zeitregeln siehe SHOW_*_SEC) ausblenden; gestartet/gelandet belegen
  // hoechstens MAX_FINISHED_ROWS Zeilen (die juengsten), den Rest fuellen anstehende Fluege.
  const bool timeValid = isTimeValid();
  const time_t nowTs = time(nullptr);
  auto isHidden = [&](const FlightEntry &e) { return timeValid && isEntryExpired(e, nowTs); };

  int finishedTotal = 0;
  for (int i = 0; i < count; i++) {
    if (!isHidden(list[i]) && list[i].kind == 1) finishedTotal++;
  }
  int finishedToSkip = finishedTotal > MAX_FINISHED_ROWS ? finishedTotal - MAX_FINISHED_ROWS : 0;

  int shown[7];
  int visible = 0;
  for (int i = 0; i < count && visible < maxRows; i++) {
    if (isHidden(list[i])) continue;
    if (list[i].kind == 1 && finishedToSkip > 0) {
      finishedToSkip--;
      continue;
    }
    shown[visible++] = i;
  }

  if (visible == 0) {
    gfx->fillRect(0, startY, BOARD_SCREEN_W, cfg.matrixHeight - startY, COL_BG);
    gfx->setTextColor(COL_DIM);
    gfx->setCursor(64, startY + 14);
    gfx->print("NO FLIGHTS SCHEDULED");
    return;
  }

  // Ungenutzte Zeilen unterhalb der letzten Flugzeile leeren
  if (visible < maxRows) {
    const int usedY = startY + visible * rowHeight;
    gfx->fillRect(0, usedY, BOARD_SCREEN_W, cfg.matrixHeight - usedY, COL_BG);
  }

  for (int i = 0; i < visible; i++) {
    int y = startY + (i * rowHeight);
    int textY = y + 3;
    FlightEntry &f = list[shown[i]];

    gfx->fillRect(0, y, BOARD_SCREEN_W, rowHeight, COL_BG);

    // TIME (x=2)
    gfx->setTextColor(COL_AMBER);
    gfx->setCursor(2, textY);
    gfx->print(f.schedTime);

    // FLIGHT (x=36, maxW=40px): bei Codeshare ein weisser Punkt hinter der operierenden Airline
    const bool hasCodeshare = f.allFlights.indexOf(' ') > 0;
    if (cfg.codeshareMarquee && hasCodeshare) {
      // Neue Slide-Animation: Hauptflug anzeigen, dann Codeshare-Nummern einzeln einblenden
      drawCodeshareAnim(36, textY, 40, f, COL_WHITE);
    } else {
      gfx->setTextColor(COL_WHITE);
      gfx->setCursor(36, textY);
      gfx->print(f.operatingFlight);
      if (hasCodeshare) {
        gfx->fillRect(36 + (int)f.operatingFlight.length() * 6 + 2, textY + 2, 2, 2, COL_WHITE);
      }
    }

    // DEST / FROM (x=86 wie der Kopf, maxW=76px - Pause & Scroll bei PALMA DE MALLORCA)
    drawClippedCellText(86, textY, 76, f.cityName, COL_AMBER, true);

    // GATE (Abflug) x=168, BELT (Ankunft) x=171: je linksbuendig und mittig unter dem Spaltenkopf
    // Abflug-Gates haben dieselbe Farbe wie die Gepaeckbaender der Ankunftstafel
    gfx->setTextColor((showDepartures || f.isBaggageBelt) ? COL_BELT : COL_CYAN);
    gfx->setCursor(showDepartures ? 168 : 171, textY);
    gfx->print(f.gateOrBelt);

    // STATUS (rechtsbuendig bis x=255, genuegend Platz fuer 9 Zeichen wie CANCELLED)
    String statusText = f.statusLabel;
    uint16_t statusCol = f.statusColor;
    // Abflug nicht gestartet und 15 min nach der geplanten Zeit: DELAYED (ersetzt ON TIME/EST)
    if (showDepartures && f.kind == 0 && timeValid && f.sortTs > 0 && (nowTs - f.sortTs) > DELAYED_AFTER_SEC) {
      statusText = "DELAYED";
      statusCol = COL_AMBER;
    }
    int stWidth = (int)statusText.length() * 6;
    int stX = 255 - stWidth;
    if (stX < 192) stX = 192;
    gfx->setTextColor(statusCol);
    gfx->setCursor(stX, textY);
    gfx->print(statusText);

    // Dezente Trennlinie
    if (i < visible - 1) {
      gfx->drawFastHLine(0, y + rowHeight - 1, BOARD_SCREEN_W, COL_LINE);
    }
  }
}

void renderMatrixDisplay() {
  if (!gfx || !displayOn) return;
  drawBoard();
  dma_display->flipDMABuffer(); // No-Op ohne Double-Buffering
}

// ============================================================================
// 10. WEB-INTERFACE MIT WLAN-SCANNER DROPDOWN & BOARD-EINSTELLUNGEN
// ============================================================================
// Gemeinsames Stylesheet der Weboberflaeche (Einstellungen & Zeitplan)
static const char PAGE_CSS[] = R"rawliteral(
    body { font-family: system-ui, -apple-system, sans-serif; background: #0f1115; color: #f4f4f5; margin: 0; padding: 16px; }
    .card { max-width: 520px; margin: 0 auto; background: #181a20; border: 1px solid #2b2e38; border-radius: 12px; padding: 20px; box-shadow: 0 10px 30px rgba(0,0,0,0.5); }
    h1 { font-size: 1.2rem; color: #ffbe0b; margin-top: 0; display: flex; justify-content: space-between; align-items: center; }
    .badge { font-size: 0.75rem; padding: 3px 8px; border-radius: 99px; background: #27272a; color: #39ff14; }
    .nav { display: flex; gap: 8px; margin-bottom: 14px; }
    .nav a { flex: 1; text-align: center; padding: 9px; border-radius: 8px; background: #27272a; color: #d4d4d8; text-decoration: none; font-size: 0.85rem; font-weight: 600; }
    .nav a.on { background: #ffbe0b; color: #000; }
    label { display: block; font-size: 0.8rem; color: #a1a1aa; margin: 12px 0 4px; font-weight: 600; }
    input, select { width: 100%; box-sizing: border-box; padding: 10px; border-radius: 8px; border: 1px solid #3f3f46; background: #09090b; color: #fff; font-size: 0.95rem; }
    .row { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; }
    .btn { width: 100%; margin-top: 18px; padding: 12px; border: none; border-radius: 8px; background: #ffbe0b; color: #000; font-weight: 700; font-size: 1rem; cursor: pointer; }
    .btn-sec { background: #27272a; color: #fff; margin-top: 8px; font-size: 0.85rem; }
    .banner { background: #14532d; border: 1px solid #22c55e; color: #bbf7d0; padding: 10px; border-radius: 8px; margin-bottom: 14px; font-size: 0.85rem; }
    .status { font-size: 0.8rem; color: #a1a1aa; margin-top: 12px; text-align: center; }
    .hint { font-size: 0.78rem; color: #a1a1aa; line-height: 1.4; margin: 6px 0 0; }
    .day { display: grid; grid-template-columns: 26px 1fr 1fr 1fr; gap: 8px; align-items: center; margin-top: 8px; }
    .day input[type=checkbox] { width: 20px; height: 20px; padding: 0; }
    .day span { font-size: 0.9rem; }
    .chk { display: flex; align-items: center; gap: 10px; margin: 14px 0 4px; }
    .chk input { width: 20px; height: 20px; padding: 0; }
    .chk label { margin: 0; font-size: 0.95rem; color: #f4f4f5; }
)rawliteral";

static String navBar(bool schedulePage) {
  return String("<div class='nav'><a href='/'") + (schedulePage ? "" : " class='on'") + ">Einstellungen</a><a href='/schedule'" +
         (schedulePage ? " class='on'" : "") + ">Zeitplan</a></div>";
}

String buildHtmlPage(const String &scannedOptions, const String &bannerMsg = "") {
  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="de">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>ESP32 HUB75 Airport Board</title>
  <style>)rawliteral" + String(PAGE_CSS) + R"rawliteral(</style>
</head>
<body>
  <div class="card">
    <h1>✈ ESP32 Airport Matrix <span class="badge">)rawliteral";

  html += isLiveApiData ? "LIVE API" : (apModeActive ? "SETUP" : "DEMO");
  html += R"rawliteral(</span></h1>)rawliteral";
  html += navBar(false);

  if (bannerMsg.length() > 0) {
    html += "<div class='banner'>" + htmlEscape(bannerMsg) + "</div>";
  }

  html += R"rawliteral(
    <form method="POST" action="/save">
      <label for="ssid">WLAN-Netzwerk (in Reichweite erkannt)</label>
      <select id="ssid" name="ssid">
        <option value="">-- WLAN auswählen (leer lassen = unverändert) --</option>
        )rawliteral" + scannedOptions + R"rawliteral(
      </select>

      <label for="pass">WLAN-Passwort</label>
      <input type="password" id="pass" name="pass" placeholder="Passwort eingeben (leer = gespeichert behalten)">

      <label for="api_key">AirLabs API-Key (leer = unverändert)</label>
      <input type="password" id="api_key" name="api_key" placeholder=")rawliteral" + String(cfg.apiKey.length() >= 10 ? "gespeichert" : "nicht gesetzt") + R"rawliteral(">

      <div class="row">
        <div>
          <label for="iata">Flughafen IATA</label>
          <input type="text" id="iata" name="iata" maxlength="3" value=")rawliteral" + htmlEscape(cfg.iataCode) + R"rawliteral(">
        </div>
        <div>
          <label for="sw_sec">Wechsel Abflug/Ankunft (Sek.)</label>
          <input type="number" id="sw_sec" name="sw_sec" min="4" max="120" value=")rawliteral" + String(cfg.switchSeconds) + R"rawliteral(">
        </div>
      </div>

      <div class="row">
        <div>
          <label for="poll_min">API Update (Min.)</label>
          <input type="number" id="poll_min" name="poll_min" min="2" max="60" value=")rawliteral" + String(cfg.pollMinutes) + R"rawliteral(">
        </div>
        <div>
          <label for="bright">LED Helligkeit (10-255)</label>
          <input type="number" id="bright" name="bright" min="10" max="255" value=")rawliteral" + String(cfg.brightness) + R"rawliteral(">
        </div>
      </div>

      <div class="row">
        <div>
          <label for="cs_marq">Codeshare-Anzeige</label>
          <select id="cs_marq" name="cs_marq">
            <option value="0" )rawliteral" + String(!cfg.codeshareMarquee ? "selected" : "") + R"rawliteral(>Nur fliegende Airline</option>
            <option value="1" )rawliteral" + String(cfg.codeshareMarquee ? "selected" : "") + R"rawliteral(>Laufschrift (Alle Nummern)</option>
          </select>
        </div>
      </div>

      <button type="submit" class="btn">Speichern &amp; Anwenden</button>
    </form>

    <form method="POST" action="/switch">
      <button type="submit" class="btn btn-sec">⇄ Jetzt zwischen Abflug &amp; Ankunft wechseln</button>
    </form>
    <form method="GET" action="/">
      <button type="submit" class="btn btn-sec">↻ WLAN-Liste neu scannen</button>
    </form>

    <div class="status">Status: )rawliteral" + htmlEscape(lastApiStatus) + " | IP: " + WiFi.localIP().toString() + R"rawliteral(</div>
  </div>
</body>
</html>)rawliteral";

  return html;
}

String scanWifiDropdownOptions() {
  int n = WiFi.scanNetworks();
  String opts = "";
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    String sel = (s == cfg.wifiSsid) ? " selected" : "";
    String esc = htmlEscape(s);
    opts += "<option value=\"" + esc + "\"" + sel + ">" + esc + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  WiFi.scanDelete();
  return opts;
}

static String minutesToHHMM(int m) {
  char buf[6];
  snprintf(buf, sizeof(buf), "%02d:%02d", m / 60, m % 60);
  return String(buf);
}

static int hhmmToMinutes(const String &s, int fallback) {
  if (s.length() != 5 || s[2] != ':') return fallback;
  const int h = s.substring(0, 2).toInt();
  const int m = s.substring(3, 5).toInt();
  return (h < 0 || h > 23 || m < 0 || m > 59) ? fallback : h * 60 + m;
}

String buildSchedulePage(const String &bannerMsg = "") {
  static const char *const DAY_NAMES[7] = {"Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag", "Sonntag"};
  static const char *const DAY_SHORT[7] = {"Mo", "Di", "Mi", "Do", "Fr", "Sa", "So"};

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="de">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Zeitplan - ESP32 Airport Board</title>
  <style>)rawliteral" + String(PAGE_CSS) + R"rawliteral(</style>
</head>
<body>
  <div class="card">
    <h1>✈ Zeitplan <span class="badge">)rawliteral";
  html += !cfg.scheduleEnabled ? "IMMER AN" : (displayOn ? "DISPLAY AN" : "DISPLAY AUS");
  html += "</span></h1>";
  html += navBar(true);
  if (bannerMsg.length() > 0) html += "<div class='banner'>" + htmlEscape(bannerMsg) + "</div>";

  html += R"rawliteral(
    <form method="POST" action="/save_schedule">
      <div class="chk">
        <input type="checkbox" id="sch_on" name="sch_on" value="1")rawliteral";
  html += cfg.scheduleEnabled ? " checked" : "";
  html += R"rawliteral(>
        <label for="sch_on">Zeitplan aktivieren</label>
      </div>
      <p class="hint">Außerhalb der Zeiten ist das Display aus und es werden keine API-Anfragen gesendet.</p>

      <label for="home">Home Airport (IATA) - Standort des Displays, bestimmt die Zeitzone des Zeitplans</label>
      <input type="text" id="home" name="home" maxlength="3" placeholder="z. B. HAM" value=")rawliteral" + htmlEscape(cfg.homeIata) + R"rawliteral(">
      <p class="hint">)rawliteral";

  struct tm t;
  if (cfg.homeIata.length() != 3) {
    html += "Kein Home Airport: der Zeitplan gilt in der Zeitzone des angezeigten Flughafens.";
  } else if (cfg.homeTzIata != cfg.homeIata) {
    html += "Zeitzone wird beim nächsten Online-Abgleich ermittelt.";
  } else {
    html += "Zeitzone: " + htmlEscape(cfg.homeTz);
  }
  if (homeLocalTime(t)) {
    char buf[40];
    snprintf(buf, sizeof(buf), " &middot; jetzt %s %02d:%02d", DAY_SHORT[(t.tm_wday + 6) % 7], t.tm_hour, t.tm_min);
    html += buf;
  }
  html += R"rawliteral(</p>

      <div class="day" style="margin-top:16px"><span></span><span class="hint">Tag</span><span class="hint">Display an</span><span class="hint">Display aus</span></div>)rawliteral";

  for (int i = 0; i < 7; i++) {
    html += "<div class='day'><input type='checkbox' name='en" + String(i) + "' value='1'" + (cfg.schedule[i].enabled ? " checked" : "") +
            "><span>" + DAY_NAMES[i] + "</span><input type='time' name='on" + String(i) + "' value='" + minutesToHHMM(cfg.schedule[i].onMin) +
            "'><input type='time' name='off" + String(i) + "' value='" + minutesToHHMM(cfg.schedule[i].offMin) + "'></div>";
  }

  html += R"rawliteral(
      <p class="hint">Haken entfernen = ganzer Tag aus. Aus-Zeit gleich oder vor der An-Zeit: das Display läuft über Mitternacht bis zur Aus-Zeit am Folgetag. Gleiche Zeiten (z. B. 00:00 und 00:00) = ganztägig an.</p>
      <button type="button" class="btn btn-sec" onclick="copyMon()">Montag auf alle Tage übertragen</button>
      <button type="submit" class="btn">Speichern &amp; Anwenden</button>
    </form>
    <script>
      function copyMon() {
        var f = document.forms[0];
        for (var i = 1; i < 7; i++) {
          f['en' + i].checked = f.en0.checked;
          f['on' + i].value = f.on0.value;
          f['off' + i].value = f.off0.value;
        }
      }
    </script>
    <div class="status">Status: )rawliteral" + htmlEscape(lastApiStatus) + R"rawliteral(</div>
  </div>
</body>
</html>)rawliteral";

  return html;
}

void setupWebServer() {
  server.on("/schedule", HTTP_GET, []() {
    server.send(200, "text/html", buildSchedulePage(server.hasArg("saved") ? "Zeitplan gespeichert." : ""));
  });

  server.on("/save_schedule", HTTP_POST, []() {
    cfg.scheduleEnabled = server.hasArg("sch_on");
    String home = server.arg("home");
    home.trim();
    home.toUpperCase();
    if (home.length() == 0) {
      cfg.homeIata = "";
    } else if (home.length() == 3 && isAlpha(home[0]) && isAlpha(home[1]) && isAlpha(home[2])) {
      cfg.homeIata = home;
    }
    for (int i = 0; i < 7; i++) {
      cfg.schedule[i].enabled = server.hasArg("en" + String(i));
      cfg.schedule[i].onMin = hhmmToMinutes(server.arg("on" + String(i)), cfg.schedule[i].onMin);
      cfg.schedule[i].offMin = hhmmToMinutes(server.arg("off" + String(i)), cfg.schedule[i].offMin);
    }
    saveConfig();
    lastSchedCheckMs = 0;   // Zeitplan sofort neu auswerten
    lastHomeTzTryMs = 0;    // Zeitzone des Home Airports gleich ermitteln
    server.sendHeader("Location", "/schedule?saved=1");
    server.send(303);
  });

  server.on("/", HTTP_GET, []() {
    String options = scanWifiDropdownOptions();
    server.send(200, "text/html", buildHtmlPage(options));
  });

  server.on("/switch", HTTP_POST, []() {
    showDepartures = !showDepartures;
    lastSwitchMs = millis();
    animFrame = 0;
    renderMatrixDisplay();
    server.sendHeader("Location", "/");
    server.send(303);
  });

  server.on("/save", HTTP_POST, []() {
    bool needsRestart = false;
    if (server.hasArg("ssid") && server.arg("ssid").length() > 0) {
      String newSsid = server.arg("ssid");
      if (newSsid != cfg.wifiSsid) {
        cfg.wifiSsid = newSsid;
        needsRestart = true;
      }
    }
    if (server.hasArg("pass") && server.arg("pass").length() > 0) {
      cfg.wifiPass = server.arg("pass");
      needsRestart = true;
    }
    if (server.hasArg("api_key") && server.arg("api_key").length() > 0) {
      cfg.apiKey = server.arg("api_key");
      cfg.apiKey.trim();
    }
    if (server.hasArg("iata") && server.arg("iata").length() == 3) {
      String iata = server.arg("iata");
      iata.toUpperCase();
      if (isAlpha(iata[0]) && isAlpha(iata[1]) && isAlpha(iata[2])) cfg.iataCode = iata;
    }
    if (server.hasArg("sw_sec")) cfg.switchSeconds = constrain(server.arg("sw_sec").toInt(), 4, 120);
    if (server.hasArg("poll_min")) cfg.pollMinutes = constrain(server.arg("poll_min").toInt(), 2, 60);
    if (server.hasArg("bright")) {
      cfg.brightness = constrain(server.arg("bright").toInt(), 10, 255);
      if (dma_display && displayOn) dma_display->setBrightness8(cfg.brightness);
    }
    if (server.hasArg("cs_marq")) cfg.codeshareMarquee = (server.arg("cs_marq") == "1");

    saveConfig();

    if (needsRestart) {
      server.send(200, "text/html", buildHtmlPage("", "Einstellungen gespeichert! ESP32 startet neu..."));
      delay(1500);
      ESP.restart();
    } else {
      // Abruf erst nach der Antwort in loop() ausfuehren: im Request ist der Heap fuer TLS oft zu knapp/fragmentiert
      refreshRequested = true;
      String options = scanWifiDropdownOptions();
      server.send(200, "text/html",
                  buildHtmlPage(options, "Einstellungen gespeichert. Flugdaten werden jetzt neu geladen - Seite in ca. 20 Sekunden neu laden, dann zeigt der Status unten das Ergebnis."));
    }
  });

  server.begin();
}

// ============================================================================
// 11. WLAN VERBINDUNG & SETUP
// ============================================================================
void connectWifiOrStartAP() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // Modem-Sleep macht TLS-Verbindungen unzuverlaessig
  if (cfg.wifiSsid.length() > 0) {
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
    unsigned long startAttempt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 15000) {
      delay(300);
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    apModeActive = false;
    MDNS.begin("airportboard"); // Erreichbar unter http://airportboard.local
    MDNS.addService("http", "tcp", 80);
    Serial.printf("WLAN verbunden: %s  IP: %s\n", cfg.wifiSsid.c_str(), WiFi.localIP().toString().c_str());
    configTzTime(cfg.timezone.c_str(), "pool.ntp.org", "time.nist.gov");
  } else {
    // Fallback Access Point fuer Ersteinrichtung
    apModeActive = true;
    WiFi.mode(WIFI_AP_STA);
    if (!WiFi.softAP(AP_SSID)) {
      Serial.println("SoftAP konnte nicht gestartet werden (zu wenig RAM?)");
    }
    apIpStr = WiFi.softAPIP().toString();
    Serial.printf("Setup-WLAN: %s  IP: %s\n", AP_SSID, apIpStr.c_str());
  }
}

// Schaltet das Display laut Zeitplan dunkel bzw. wieder ein. Im Dunkeln bleibt das Panel am DMA-Scan
// (schwarzes Bild, Helligkeit 0), damit keine Zeile stehenbleibt; es gibt weder Zeichnen noch API-Abrufe.
void setDisplayPower(bool on) {
  displayOn = on;
  if (!dma_display) return;
  if (on) {
    dma_display->setBrightness8(cfg.brightness);
    animFrame = 0;
    lastSwitchMs = millis();
    lastClockStr = "";
    refreshRequested = true; // Daten sind veraltet: beim Einschalten sofort neu laden
    Serial.println("Zeitplan: Display AN");
  } else {
    dma_display->clearScreen();
    dma_display->setBrightness8(0);
    Serial.println("Zeitplan: Display AUS (keine API-Abrufe)");
  }
}

void setup() {
  Serial.begin(115200);
  Serial.printf("\nStart, Reset-Grund: %d (1=Power-on 3=Software 4=Panic 5/6/7=Watchdog 9=Brownout)\n", (int)esp_reset_reason());
  loadConfig();

  // WLAN-Treiber zuerst initialisieren: Der DMA-Puffer der Matrix belegt sonst fast den
  // gesamten internen RAM und esp_wifi_init scheitert mit ESP_ERR_NO_MEM
  WiFi.mode(WIFI_STA);
  Serial.printf("Freier Heap nach WLAN-Init: %u (groesster Block %u)\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  // HUB75 / HUB75E: 4 Panels 128x64 als U (2x2) = 256x128
  HUB75_I2S_CFG mxconfig(BOARD_PANEL_RES_X, BOARD_PANEL_RES_Y, BOARD_PANEL_CHAIN);
  mxconfig.gpio.r1 = BOARD_R1_PIN;
  mxconfig.gpio.g1 = BOARD_G1_PIN;
  mxconfig.gpio.b1 = BOARD_B1_PIN;
  mxconfig.gpio.r2 = BOARD_R2_PIN;
  mxconfig.gpio.g2 = BOARD_G2_PIN;
  mxconfig.gpio.b2 = BOARD_B2_PIN;
  mxconfig.gpio.a = BOARD_A_PIN;
  mxconfig.gpio.b = BOARD_B_PIN;
  mxconfig.gpio.c = BOARD_C_PIN;
  mxconfig.gpio.d = BOARD_D_PIN;
  mxconfig.gpio.e = BOARD_E_PIN;
  mxconfig.gpio.lat = BOARD_LAT_PIN;
  mxconfig.gpio.oe = BOARD_OE_PIN;
  mxconfig.gpio.clk = BOARD_CLK_PIN;
  mxconfig.clkphase = false;
  mxconfig.double_buff = BOARD_DOUBLE_BUFFER;

  Serial.println("Display-Init startet...");
  dma_display = new MatrixPanel_I2S_DMA(mxconfig);
  if (!dma_display->begin()) {
    Serial.println("HUB75 DMA Init fehlgeschlagen (zu wenig RAM?)");
  }
  dma_display->setBrightness8(cfg.brightness);
  dma_display->clearScreen();
  Serial.printf("Freier Heap nach Display-Init: %u (groesster Block %u)\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  gfx = new BoardDisplay(*dma_display, BOARD_PANEL_ROWS, BOARD_PANEL_COLS, BOARD_PANEL_RES_X, BOARD_PANEL_RES_Y);

  // Farben initialisieren
  COL_BG = gfx->color565(0, 0, 0);
  COL_HEADER_BG = gfx->color565(22, 16, 4);
  COL_AMBER = gfx->color565(255, 190, 11);
  COL_WHITE = gfx->color565(255, 255, 255);
  COL_GREEN = gfx->color565(40, 255, 30);
  COL_RED = gfx->color565(255, 45, 45);
  COL_CYAN = gfx->color565(0, 225, 255);
  COL_BELT = gfx->color565(125, 210, 255);
  COL_DIM = gfx->color565(150, 150, 160);
  COL_LINE = gfx->color565(28, 24, 16);

  loadDemoData();
  renderMatrixDisplay();

  connectWifiOrStartAP();
  setupWebServer();

  if (!apModeActive) {
    // Uhrzeit abwarten, damit der Zeitplan beim Start ausgewertet werden kann
    for (int i = 0; i < 50 && !isTimeValid(); i++) delay(200);
    if (!scheduleAllowsDisplay()) {
      setDisplayPower(false);
      refreshRequested = false;
      Serial.println("Start im dunklen Zeitfenster: keine API-Abrufe");
    } else {
      updateAllFlightData();
      infoUntilMs = millis() + 20000UL;
    }
  }
  renderMatrixDisplay();
}

void loop() {
  server.handleClient();

  unsigned long nowMs = millis();

  // Zeitplan (einmal pro Sekunde); die Zeitzone des Home Airports wird bei Bedarf online ermittelt
  if (nowMs - lastSchedCheckMs >= 1000 || lastSchedCheckMs == 0) {
    lastSchedCheckMs = nowMs;
    if (!apModeActive && WiFi.status() == WL_CONNECTED && cfg.homeIata.length() == 3 && cfg.homeTzIata != cfg.homeIata &&
        (lastHomeTzTryMs == 0 || nowMs - lastHomeTzTryMs >= 60000UL)) {
      lastHomeTzTryMs = nowMs ? nowMs : 1;
      ensureHomeTimezone();
    }
    const bool wantOn = scheduleAllowsDisplay();
    if (wantOn != displayOn) setDisplayPower(wantOn);
  }
  if (!displayOn) {
    delay(20);
    return;
  }
  if (infoUntilMs != 0 && nowMs >= infoUntilMs) {
    infoUntilMs = 0;
    lastSwitchMs = nowMs;
    renderMatrixDisplay();
  }
  const bool infoActive = nowMs < infoUntilMs;

  // Automatischer Wechsel zwischen DEPARTURES und ARRIVALS
  if (!infoActive && !apModeActive && (nowMs - lastSwitchMs >= (unsigned long)cfg.switchSeconds * 1000UL)) {
    lastSwitchMs = nowMs;
    showDepartures = !showDepartures;
    animFrame = 0;
    renderMatrixDisplay();
  }

  // Regelmaessiger AirLabs API Abruf
  if (!apModeActive && (refreshRequested || nowMs - lastPollMs >= (unsigned long)cfg.pollMinutes * 60000UL)) {
    refreshRequested = false;
    lastPollMs = nowMs;
    updateAllFlightData();
    renderMatrixDisplay();
  }

  // Fluessige Animation fuer lange Ortsnamen (PALMA DE MALLORCA) & Codeshare-Laufschrift;
  // sonst nur neu zeichnen, wenn sich die Uhrzeit aendert (weniger Flackern)
  if (nowMs - lastAnimMs >= 90) {
    lastAnimMs = nowMs;
    String clk = apModeActive ? String("") : getCurrentClockHHMM();
    if (clk != lastClockStr) {
      // Uhrzeit hat sich geaendert: einmal komplett neu zeichnen
      lastClockStr = clk;
      if (animNeeded) animFrame++;
      renderMatrixDisplay();
    } else if (animNeeded) {
      animFrame++;
      renderAnimCellsOnly();
    }
  }
}
