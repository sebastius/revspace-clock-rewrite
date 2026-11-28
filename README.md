# revspace-clock-rewrite

Firmware voor de 16-segment klok / ESP-krant van [RevSpace](https://revspace.nl), op een ESP8266 (ESP-12F).

> **Disclaimer:** deze versie is grotendeels herschreven door een AI-assistent, op basis van de originele code hieronder. Het compileert, maar is (nog) niet uitgebreid getest op de echte hardware. Kijk dus even mee voordat je het in de space hangt.

## Voorgangers

- [sebastius/revspace-clock](https://github.com/sebastius/revspace-clock): de oorspronkelijke klok
- [sebastius/esp8266_textmarquee](https://github.com/sebastius/esp8266_textmarquee): de MQTT-versie met animaties (ESP-krant)
- [sebastius/libm5451](https://github.com/sebastius/libm5451): de display-library (`Sixteen.h`), wordt hier als dependency gebruikt

## Wat is er anders

- **Betrouwbare tijd.** Hij gebruikt de ingebouwde SNTP van de ESP8266-core, die elk uur op de achtergrond synct. Zomer- en wintertijd volgen uit de TZ-string `CET-1CEST,M3.5.0,M10.5.0/3`. Tot de eerste sync staat er `--:--:--` in plaats van een verkeerde tijd.
  - Het oude probleem: als de NTP-sync bij het opstarten mislukte, liep de klok vanaf 00:00. Een NTP-antwoord dat te laat binnenkwam bleef in de buffer liggen en zette de klok bij de volgende sync 3 uur terug.
- **Niets blokkeert meer.** Animaties gaan in een wachtrij en worden stap voor stap afgespeeld. MQTT en de klok blijven ondertussen gewoon lopen.
- **Veilige MQTT-afhandeling.** Payloads worden veilig gekopieerd en de client-ID is uniek per chip. Sensoralarmen komen hooguit eens per 10 minuten en de deurbel gaat voor alles.
- **Geen crashes meer door een ontbrekende `return`** in functies met een returntype (in de oude code `ntpsync()` en `sendNTPpacket()`).
- **OTA-updates** via `revspace-klok.local`.
- **Wifi-portal.** Lukt verbinden 3 minuten niet, dan start access point `revspace-klok` om een ander netwerk in te stellen. Komt er 5 minuten niemand op het portal, dan sluit het en probeert de klok de opgeslagen wifi opnieuw.
- **Reset-reden.** Na een herstart publiceert de klok op `revspace/espkrant/reset` waarom hij opnieuw is opgestart.

## MQTT-topics

| Topic | Effect |
|---|---|
| `revspace/state` | `open`: klok aan, anders: sluitanimatie en display uit |
| `revspace/button/nomz` | nomz-animatie |
| `revspace/button/doorbell` | deurbel-animatie |
| `revspace/sensors/co2` | `CO2-DANGER` boven 1600 ppm |
| `revspace/sensors/humidity` | `ZAPGEVAAR` onder 32% |

## Bouwen en flashen

Nodig: [PlatformIO](https://platformio.org).

1. Kopieer `secrets.example.ini` naar `secrets.ini` en vul een OTA-wachtwoord en een portal-wachtwoord in (minstens 8 tekens).
2. De eerste keer flash je via serieel: met een USB-serieeladapter op 3,3 V, en GPIO0 aan GND tijdens het opstarten.
   ```
   pio run -t upload
   pio device monitor
   ```
3. Daarna kan het draadloos:
   ```
   pio run -e esp12f_ota -t upload
   ```
   Werkt mDNS niet op het netwerk, zet dan het IP-adres bij `upload_port` in `platformio.ini`.

Pinnen (GPIO): data 5, klok 4, 2, 14, 12 en 13, één klokpin per displaymodule van links naar rechts.

## Licentie

CC0, net als het origineel.
