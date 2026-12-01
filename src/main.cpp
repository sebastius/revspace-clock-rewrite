/*
  RevSpace klok / ESP-krant, v2

  Disclaimer: deze versie is grotendeels herschreven door een AI-assistent, op
  basis van sebastius/revspace-clock en sebastius/esp8266_textmarquee.

  Verschillen met de oude versies:
  - Tijd via de ingebouwde SNTP van de ESP8266-core. Die synct op de achtergrond
    (elk uur), probeert zelf opnieuw en rekent zomer/wintertijd zelf uit met een
    POSIX TZ-string. Time.h en Timezone.h zijn niet meer nodig.
  - Tot de eerste geslaagde sync staat er "--:--:--" in plaats van een verkeerde tijd.
  - Niets blokkeert meer: animaties gaan in een wachtrij en worden in loop()
    stap voor stap afgespeeld, zodat MQTT en de klok blijven lopen.
  - MQTT-payloads worden veilig gekopieerd (geen buffer-overflows meer).
  - OTA-updates via ArduinoOTA (hostnaam revspace-klok.local).
  - Instelportal (WiFiManager, open AP "revspace-klok", http://192.168.4.1):
    wifi en MQTT-server instellen. Gaat open met de GPIO0-knop (nog een keer
    drukken sluit hem). Zonder bezoekers sluit het portal na 5 minuten. De klok
    blijft ondertussen lopen. Valt de wifi weg, dan verbindt hij zelf opnieuw.
*/

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <WiFiManager.h>
#include <coredecls.h>  // settimeofday_cb
#include <time.h>
#include <Sixteen.h>

// ---------- Instellingen ----------
// Wifi wordt ingesteld via het portal; de ESP onthoudt het netwerk zelf.

const char* HOSTNAME = "revspace-klok";  // mDNS/OTA-naam en naam van het portal-AP

// OTA-wachtwoord komt uit secrets.ini (via build_flags)
#ifndef OTA_PASSWORD
#error "OTA_PASSWORD ontbreekt: maak secrets.ini aan (zie secrets.example.ini)"
#endif

const uint8_t  PORTAL_BUTTON_PIN = 0;  // GPIO0 (flash-knop), actief laag

const uint16_t PORTAL_TIMEOUT_S  = 5 * 60;           // portal zonder bezoekers sluit na 5 min

// MQTT-standaardwaarden; aan te passen via het portal (opgeslagen in /mqtt.cfg)
struct MqttConfig {
  char server[64] = "mosquitto.space.revspace.nl";
  char port[6]    = "1883";
  char user[32]   = "";
  char pass[64]   = "";
} mqttCfg;
const char* MQTT_CFG_FILE = "/mqtt.cfg";

const char* TOPIC_STATE    = "revspace/state";
const char* TOPIC_NOMZ     = "revspace/button/nomz";
const char* TOPIC_DOORBELL = "revspace/button/doorbell";
const char* TOPIC_CO2      = "revspace/sensors/co2";
const char* TOPIC_HUMIDITY = "revspace/sensors/humidity";

// Europe/Amsterdam: CET (UTC+1), CEST (UTC+2) van laatste zondag maart 02:00
// tot laatste zondag oktober 03:00.
const char* TZ_INFO = "CET-1CEST,M3.5.0,M10.5.0/3";

const uint16_t CO2_LIMIT      = 1600;  // ppm
const uint8_t  HUMIDITY_LIMIT = 32;    // %
const uint32_t ALERT_COOLDOWN_MS  = 10UL * 60 * 1000;  // sensor-alarm max 1x per 10 min
const uint32_t BUTTON_COOLDOWN_MS = 5UL * 1000;        // knop-debounce

WiFiManager wm;

// ---------- Display ----------
Sixteen display;
int displayWidth = 0;  // aantal tekens (2 per scherm)

// ---------- Tijd ----------
volatile bool timeSynced = false;
volatile uint32_t lastSyncMillis = 0;

void onTimeSet(bool fromSntp) {
  if (fromSntp) {
    timeSynced = true;
    lastSyncMillis = millis();
  }
}

// ---------- Animatie-wachtrij (niet-blokkerend) ----------
struct Step {
  char text[24];
  uint16_t holdMs;    // hoe lang tonen (bij scrollen: begin- en eindpauze)
  uint16_t scrollMs;  // >0: scroll per teken als tekst breder is dan display
};

const uint8_t QUEUE_SIZE = 160;
Step queue[QUEUE_SIZE];
uint8_t qHead = 0, qCount = 0;

Step cur;
bool playing = false;
uint8_t scrollOffset = 0;
uint32_t stepDeadline = 0;

bool enqueue(const char* text, uint16_t holdMs, uint16_t scrollMs = 0) {
  if (qCount >= QUEUE_SIZE) return false;
  Step& s = queue[(qHead + qCount) % QUEUE_SIZE];
  strncpy(s.text, text, sizeof(s.text) - 1);
  s.text[sizeof(s.text) - 1] = '\0';
  s.holdMs = holdMs;
  s.scrollMs = scrollMs;
  qCount++;
  return true;
}

void clearQueue() {
  qCount = 0;
  playing = false;
}

bool deadlinePassed(uint32_t deadline) {
  return (int32_t)(millis() - deadline) >= 0;  // overflow-veilig
}

// Geeft true terug zolang er een animatie loopt.
bool animationTick() {
  if (!playing) {
    if (qCount == 0) return false;
    cur = queue[qHead];
    qHead = (qHead + 1) % QUEUE_SIZE;
    qCount--;
    playing = true;
    scrollOffset = 0;
    display.ltr(cur.text);
    stepDeadline = millis() + cur.holdMs;
    return true;
  }

  if (!deadlinePassed(stepDeadline)) return true;

  int len = strlen(cur.text);
  int maxOffset = len - displayWidth;
  if (cur.scrollMs > 0 && scrollOffset < maxOffset) {
    scrollOffset++;
    display.ltr(cur.text + scrollOffset);
    stepDeadline = millis() + (scrollOffset == maxOffset ? cur.holdMs : cur.scrollMs);
    return true;
  }

  playing = false;
  return qCount > 0;
}

// ---------- Animaties ----------
void animSpaceClosed() {
  const char* frames[] = {"[88888888]", "-[888888]-", "--[8888]--", "---[88]---",
                          "----[]----", "  --[]--  ", "    []    ", "          "};
  for (auto f : frames) enqueue(f, 100);
}

void animNomz() {
  for (uint8_t i = 0; i < 20; i++) {
    enqueue("   nomz   ", 500);
    enqueue("          ", 100);
    enqueue("nomz  nomz", 500);
    enqueue("          ", 100);
  }
}

void animDoorbell() {
  for (uint8_t i = 0; i < 10; i++) {
    enqueue("  deurbel ", 200);
    enqueue("          ", 100);
  }
}

void animCo2() {
  for (uint8_t i = 0; i < 10; i++) {
    enqueue("CO2-DANGER", 500);
    enqueue("          ", 500);
  }
}

void animHumidity() {
  for (uint8_t i = 0; i < 10; i++) {
    enqueue("ZAPGEVAAR ", 200);
    enqueue(" ZAPGEVAAR", 200);
  }
  for (uint8_t i = 0; i < 5; i++) {
    enqueue("DROGE     ", 200);
    enqueue("     LUCHT", 200);
  }
}

// ---------- Klokweergave ----------
bool spaceOpen = true;  // tot we iets anders horen via MQTT
int lastShownSecond = -1;

void renderClock() {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  if (t.tm_sec == lastShownSecond) return;
  lastShownSecond = t.tm_sec;

  char buf[24];

  if (!spaceOpen) {
    display.ltr("          ");
    return;
  }

  if (!timeSynced) {
    // Liever geen tijd dan een verkeerde tijd.
    if (wm.getConfigPortalActive())            display.ltr("WIFI-SETUP");
    else if (WiFi.status() == WL_CONNECTED)     display.ltr(" --:--:-- ");
    else                                        display.ltr(" geen wifi");
    return;
  }

  // Oudejaarsaftelling: 31-12 23:59
  if (t.tm_mon == 11 && t.tm_mday == 31 && t.tm_hour == 23 && t.tm_min == 59) {
    int togo = 60 - t.tm_sec;
    if (togo < 10) {
      memset(buf, '0' + togo, 10);
      buf[10] = '\0';
    } else {
      snprintf(buf, sizeof(buf), "----%02d----", togo);
    }
    display.ltr(buf);
    return;
  }

  // Nieuwjaar: 01-01 00:00, om de seconde wisselen
  if (t.tm_mon == 0 && t.tm_mday == 1 && t.tm_hour == 0 && t.tm_min == 0) {
    int y = t.tm_year + 1900;
    if (t.tm_sec % 2 == 0) snprintf(buf, sizeof(buf), "Happy %d", y);
    else                   snprintf(buf, sizeof(buf), "*-*%d*-*", y);
    display.ltr(buf);
    return;
  }

  snprintf(buf, sizeof(buf), " %02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
  display.ltr(buf);
}

// ---------- MQTT ----------
WiFiClient espClient;
PubSubClient mqtt(espClient);
char mqttClientId[32];
uint32_t lastMqttAttempt = 0;
uint32_t lastCo2Alert = 0, lastHumidityAlert = 0, lastNomz = 0, lastDoorbell = 0;
bool co2Alerted = false, humidityAlerted = false, nomzSeen = false, doorbellSeen = false;

bool cooledDown(bool seen, uint32_t last, uint32_t cooldown) {
  return !seen || (millis() - last) >= cooldown;
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  char msg[64];
  unsigned int n = min(length, (unsigned int)(sizeof(msg) - 1));
  memcpy(msg, payload, n);
  msg[n] = '\0';

  Serial.printf("MQTT %s: %s\n", topic, msg);

  if (strcmp(topic, TOPIC_STATE) == 0) {
    bool open = strcmp(msg, "open") == 0;
    if (spaceOpen && !open) animSpaceClosed();
    spaceOpen = open;
    lastShownSecond = -1;  // meteen opnieuw tekenen
  } else if (strcmp(topic, TOPIC_DOORBELL) == 0) {
    if (cooledDown(doorbellSeen, lastDoorbell, BUTTON_COOLDOWN_MS)) {
      clearQueue();  // deurbel gaat voor alles
      animDoorbell();
      doorbellSeen = true;
      lastDoorbell = millis();
    }
  } else if (strcmp(topic, TOPIC_NOMZ) == 0) {
    if (cooledDown(nomzSeen, lastNomz, BUTTON_COOLDOWN_MS)) {
      animNomz();
      nomzSeen = true;
      lastNomz = millis();
    }
  } else if (strcmp(topic, TOPIC_CO2) == 0) {
    int ppm = atoi(msg);  // "1234 PPM" -> 1234
    if (ppm > CO2_LIMIT && cooledDown(co2Alerted, lastCo2Alert, ALERT_COOLDOWN_MS)) {
      animCo2();
      co2Alerted = true;
      lastCo2Alert = millis();
    }
  } else if (strcmp(topic, TOPIC_HUMIDITY) == 0) {
    float rh = atof(msg);  // "31.5 %" -> 31.5
    if (rh > 0 && rh < HUMIDITY_LIMIT &&
        cooledDown(humidityAlerted, lastHumidityAlert, ALERT_COOLDOWN_MS)) {
      animHumidity();
      humidityAlerted = true;
      lastHumidityAlert = millis();
    }
  }
}

void mqttTick() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (mqtt.connected()) {
    mqtt.loop();
    return;
  }

  if (millis() - lastMqttAttempt < 5000) return;
  lastMqttAttempt = millis();

  Serial.print("MQTT verbinden... ");
  bool ok = mqttCfg.user[0]
    ? mqtt.connect(mqttClientId, mqttCfg.user, mqttCfg.pass)
    : mqtt.connect(mqttClientId);
  if (ok) {
    Serial.println("ok");
    mqtt.publish("revspace/espkrant", "hello world");
    static bool resetReported = false;
    if (!resetReported) {
      mqtt.publish("revspace/espkrant/reset", ESP.getResetReason().c_str());
      resetReported = true;
    }
    mqtt.subscribe(TOPIC_STATE);
    mqtt.subscribe(TOPIC_NOMZ);
    mqtt.subscribe(TOPIC_DOORBELL);
    mqtt.subscribe(TOPIC_CO2);
    mqtt.subscribe(TOPIC_HUMIDITY);
  } else {
    Serial.printf("mislukt, rc=%d\n", mqtt.state());
  }
}

// ---------- MQTT-config in flash ----------
static void readLine(File& f, char* dst, size_t size) {
  String line = f.readStringUntil('\n');
  line.trim();
  strncpy(dst, line.c_str(), size - 1);
  dst[size - 1] = '\0';
}

void loadMqttConfig() {
  File f = LittleFS.open(MQTT_CFG_FILE, "r");
  if (!f) {
    Serial.println("Geen MQTT-config opgeslagen, standaardwaarden");
    return;
  }
  readLine(f, mqttCfg.server, sizeof(mqttCfg.server));
  readLine(f, mqttCfg.port, sizeof(mqttCfg.port));
  readLine(f, mqttCfg.user, sizeof(mqttCfg.user));
  readLine(f, mqttCfg.pass, sizeof(mqttCfg.pass));
  f.close();
}

void saveMqttConfig() {
  File f = LittleFS.open(MQTT_CFG_FILE, "w");
  if (!f) {
    Serial.println("MQTT-config opslaan mislukt");
    return;
  }
  f.printf("%s\n%s\n%s\n%s\n", mqttCfg.server, mqttCfg.port, mqttCfg.user, mqttCfg.pass);
  f.close();
}

void applyMqttConfig() {
  int port = atoi(mqttCfg.port);
  if (port <= 0 || port > 65535) port = 1883;
  mqtt.disconnect();
  mqtt.setServer(mqttCfg.server, port);
  lastMqttAttempt = 0;  // meteen opnieuw verbinden
  Serial.printf("MQTT-server: %s:%d%s\n", mqttCfg.server, port, mqttCfg.user[0] ? " (met login)" : "");
}

// ---------- Wifi + portal ----------
uint32_t lastPortalNotice = 0;

WiFiManagerParameter* pServer;
WiFiManagerParameter* pPort;
WiFiManagerParameter* pUser;
WiFiManagerParameter* pPass;

void onPortalParamsSaved() {
  auto copy = [](char* dst, size_t size, WiFiManagerParameter* p) {
    strncpy(dst, p->getValue(), size - 1);
    dst[size - 1] = '\0';
  };
  copy(mqttCfg.server, sizeof(mqttCfg.server), pServer);
  copy(mqttCfg.port, sizeof(mqttCfg.port), pPort);
  copy(mqttCfg.user, sizeof(mqttCfg.user), pUser);
  copy(mqttCfg.pass, sizeof(mqttCfg.pass), pPass);
  saveMqttConfig();
  applyMqttConfig();
}

void setupPortal() {
  pServer = new WiFiManagerParameter("mqtt_server", "MQTT-server", mqttCfg.server, sizeof(mqttCfg.server) - 1);
  pPort   = new WiFiManagerParameter("mqtt_port", "MQTT-poort", mqttCfg.port, sizeof(mqttCfg.port) - 1,
                                     "type='number' min='1' max='65535'");
  pUser   = new WiFiManagerParameter("mqtt_user", "MQTT-gebruiker (optioneel)", mqttCfg.user, sizeof(mqttCfg.user) - 1);
  pPass   = new WiFiManagerParameter("mqtt_pass", "MQTT-wachtwoord (optioneel)", mqttCfg.pass, sizeof(mqttCfg.pass) - 1,
                                     "type='password'");
  wm.addParameter(pServer);
  wm.addParameter(pPort);
  wm.addParameter(pUser);
  wm.addParameter(pPass);
  wm.setParamsPage(true);  // MQTT op een eigen pagina, los van wifi
  wm.setSaveParamsCallback(onPortalParamsSaved);

  // Bewust zonder "update": het portal heeft geen wachtwoord, firmware gaat via OTA.
  const char* menu[] = {"wifi", "param", "info", "restart", "exit"};
  wm.setMenu(menu, sizeof(menu) / sizeof(menu[0]));

  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_S);
  wm.setTitle("RevSpace klok");
  wm.setHostname(HOSTNAME);
}

void startPortal(const char* reason) {
  Serial.printf("Portal starten (%s)\n", reason);
  lastPortalNotice = 0;
  wm.startConfigPortal(HOSTNAME, nullptr);  // open AP, niet-blokkerend
}

// GPIO0-knop: indrukken opent het portal, nog een keer drukken sluit het.
void buttonTick() {
  static bool lastState = HIGH;
  static uint32_t changedAt = 0;
  static bool handled = false;

  bool state = digitalRead(PORTAL_BUTTON_PIN);
  if (state != lastState) {
    lastState = state;
    changedAt = millis();
    handled = false;
    return;
  }
  if (state == LOW && !handled && millis() - changedAt > 50) {
    handled = true;
    if (wm.getConfigPortalActive()) {
      Serial.println("Knop: portal sluiten");
      wm.stopConfigPortal();
    } else {
      startPortal("knop");
    }
  }
}

void wifiTick() {
  if (wm.getConfigPortalActive()) {
    if (wm.process()) {
      Serial.println("Portal: nieuw netwerk opgeslagen en verbonden");
    }
    if (!wm.getConfigPortalActive()) {
      Serial.println("Portal gesloten");
      WiFi.mode(WIFI_STA);
      if (WiFi.status() != WL_CONNECTED) WiFi.begin();  // opgeslagen wifi opnieuw
      lastShownSecond = -1;
    } else if (qCount == 0 && !playing && millis() - lastPortalNotice > 30000) {
      lastPortalNotice = millis();
      char msg[48];
      snprintf(msg, sizeof(msg), "WIFI-SETUP: %s", HOSTNAME);
      enqueue(msg, 1000, 200);
    }
    return;
  }
  // Buiten het portal regelt de ESP het herverbinden zelf (setAutoReconnect).
}

// ---------- OTA ----------
bool otaStarted = false;

void otaTick() {
  if (!otaStarted) {
    if (WiFi.status() != WL_CONNECTED) return;
    ArduinoOTA.setHostname(HOSTNAME);
    ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([]() {
      clearQueue();
      mqtt.disconnect();
      display.ltr("OTA UPDATE");
    });
    ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
      char buf[16];
      snprintf(buf, sizeof(buf), " OTA %3u%%", done / (total / 100));
      display.ltr(buf);
    });
    ArduinoOTA.onEnd([]() { display.ltr("OTA KLAAR "); });
    ArduinoOTA.onError([](ota_error_t e) {
      Serial.printf("OTA fout %u\n", e);
      display.ltr("OTA FOUT  ");
      lastShownSecond = -1;
    });
    ArduinoOTA.begin();
    otaStarted = true;
    Serial.printf("OTA klaar op %s.local (%s)\n", HOSTNAME, WiFi.localIP().toString().c_str());
  }
  ArduinoOTA.handle();
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  Serial.println();
  Serial.printf("Reset-reden: %s\n", ESP.getResetReason().c_str());

  display.addScreen(5, 4);
  display.addScreen(5, 2);
  display.addScreen(5, 14);
  display.addScreen(5, 12);
  display.addScreen(5, 13);
  displayWidth = display.numScreens * 2;
  display.ltr("Connecting");

  snprintf(mqttClientId, sizeof(mqttClientId), "revspace-klok-%06x", ESP.getChipId());

  pinMode(PORTAL_BUTTON_PIN, INPUT_PULLUP);

  LittleFS.begin();  // formatteert zelf als er nog geen bestandssysteem is
  loadMqttConfig();

  WiFi.persistent(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.hostname(HOSTNAME);
  if (WiFi.SSID().length() > 0) {
    WiFi.begin();  // opgeslagen netwerk
    Serial.printf("Wifi: verbinden met %s\n", WiFi.SSID().c_str());
  } else {
    Serial.println("Wifi: nog geen netwerk ingesteld, druk op de GPIO0-knop voor het portal");
  }

  setupPortal();

  settimeofday_cb(onTimeSet);
  configTime(TZ_INFO, "pool.ntp.org", "nl.pool.ntp.org", "time.cloudflare.com");

  applyMqttConfig();
  mqtt.setCallback(onMqttMessage);
  mqtt.setSocketTimeout(5);
}

void loop() {
  buttonTick();
  wifiTick();
  otaTick();
  mqttTick();

  if (animationTick()) {
    lastShownSecond = -1;  // na de animatie direct de klok terugzetten
  } else {
    renderClock();
  }

  static uint32_t lastLog = 0;
  if (millis() - lastLog > 60000) {
    lastLog = millis();
    time_t now = time(nullptr);
    Serial.printf("%s synced=%d (%lus geleden) wifi=%d mqtt=%d heap=%u\n",
                  ctime(&now), timeSynced, (millis() - lastSyncMillis) / 1000,
                  WiFi.status() == WL_CONNECTED, mqtt.connected(), ESP.getFreeHeap());
  }
}
