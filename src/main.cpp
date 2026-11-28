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
  - Wifi-portal (WiFiManager): lukt verbinden met de opgeslagen wifi een paar
    minuten niet, dan start AP "revspace-klok" waarop je een ander netwerk kunt
    instellen. Zonder bezoekers sluit het portal weer en probeert de klok de
    oude wifi opnieuw. De klok blijft ondertussen gewoon lopen.
*/

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <WiFiManager.h>
#include <coredecls.h>  // settimeofday_cb
#include <time.h>
#include <Sixteen.h>

// ---------- Instellingen ----------
// Standaard-wifi, alleen gebruikt als er nog niets opgeslagen is (eerste boot).
// Daarna onthoudt de ESP het netwerk dat hij het laatst gebruikt heeft.
const char* WIFI_SSID = "revspace-pub-2.4ghz";
const char* WIFI_PASS = "";

const char* HOSTNAME = "revspace-klok";  // mDNS/OTA-naam en naam van het portal-AP

// Wachtwoorden komen uit secrets.ini (via build_flags)
#ifndef OTA_PASSWORD
#error "OTA_PASSWORD ontbreekt: maak secrets.ini aan (zie secrets.example.ini)"
#endif
#ifndef PORTAL_PASSWORD
#error "PORTAL_PASSWORD ontbreekt: maak secrets.ini aan (zie secrets.example.ini)"
#endif

const uint32_t WIFI_GRACE_MS     = 3UL * 60 * 1000;  // zo lang offline voor het portal opent
const uint16_t PORTAL_TIMEOUT_S  = 5 * 60;           // portal zonder bezoekers sluit na 5 min

const char* MQTT_SERVER = "mosquitto.space.revspace.nl";
const uint16_t MQTT_PORT = 1883;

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
  if (mqtt.connect(mqttClientId)) {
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

// ---------- Wifi + portal ----------
uint32_t offlineSince = 0;
uint32_t lastPortalNotice = 0;

void wifiTick() {
  if (wm.getConfigPortalActive()) {
    if (wm.process()) {
      Serial.println("Portal: nieuw netwerk opgeslagen en verbonden");
    }
    if (!wm.getConfigPortalActive()) {
      // Portal gesloten (timeout of opgeslagen): opnieuw met opgeslagen wifi
      Serial.println("Portal gesloten");
      WiFi.mode(WIFI_STA);
      WiFi.begin();
      offlineSince = millis();
    } else if (qCount == 0 && !playing && millis() - lastPortalNotice > 30000) {
      lastPortalNotice = millis();
      char msg[48];
      snprintf(msg, sizeof(msg), "WIFI-SETUP: %s", HOSTNAME);
      enqueue(msg, 1000, 200);
    }
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    offlineSince = 0;
    return;
  }

  if (offlineSince == 0) offlineSince = millis();
  if (millis() - offlineSince > WIFI_GRACE_MS) {
    Serial.println("Geen wifi, portal starten");
    lastPortalNotice = 0;
    wm.startConfigPortal(HOSTNAME, PORTAL_PASSWORD);  // niet-blokkerend
  }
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

  WiFi.persistent(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.hostname(HOSTNAME);
  if (WiFi.SSID().length() == 0) {
    WiFi.begin(WIFI_SSID, WIFI_PASS);  // eerste boot: standaardnetwerk opslaan
  } else {
    WiFi.begin();  // opgeslagen netwerk
  }
  Serial.printf("Wifi: verbinden met %s\n", WiFi.SSID().c_str());

  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_S);
  wm.setTitle("RevSpace klok");

  settimeofday_cb(onTimeSet);
  configTime(TZ_INFO, "pool.ntp.org", "nl.pool.ntp.org", "time.cloudflare.com");

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setSocketTimeout(5);
}

void loop() {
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
