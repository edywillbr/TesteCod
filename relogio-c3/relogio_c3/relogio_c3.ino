/*
  Relógio da luminária — ESP32-C3 + e-paper
  Placa:   ESP32-C3 Mini com tela OLED 0,42" (72x40, SSD1306, I2C nos GPIO 5/6)
  Display: WeAct Studio 1.54" e-paper 200x200 (controlador SSD1681)

  Mostra hora, data, saudação ("Bom dia, <nome>"), clima e previsão de 2 dias.
  Luz da luminária em dois níveis (80% / 100%) e alarme com dias da semana.
  Como o e-paper não tem toque, os ajustes (Wi-Fi, nome, alarme, luz) ficam numa
  página web: abra no navegador o endereço mostrado na telinha OLED
  (ou http://relogio.local).
  Sem Wi-Fi cadastrado (ou se a rede não responder), a placa cria a rede
  "Relogio-C3" (senha "relogio123"): conecte nela e abra http://192.168.4.1.

  Bibliotecas (Arduino IDE > Gerenciar bibliotecas):
    - GxEPD2        (Jean-Marc Zingg) + Adafruit GFX (dependência)
    - ArduinoJson   (Benoit Blanchon, versão 7.x)
    - U8g2          (oliver) — telinha OLED da placa

  Ferramentas > Placa: "ESP32C3 Dev Module" | USB CDC On Boot: "Enabled"
  (pacote esp32 da Espressif, versão 3.x)
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <SPI.h>
#include <Wire.h>
#include <time.h>
#include <GxEPD2_BW.h>
#include <U8g2lib.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>

// ---------- Configuração ----------
// O Wi-Fi é cadastrado pela página de ajustes. Opcional: um secrets.h (fora do Git,
// copie de secrets.example.h) define a rede usada enquanto nada foi cadastrado.
#if __has_include("secrets.h")
#include "secrets.h"
#else
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";
#endif

const char* AP_SSID = "Relogio-C3";   // rede criada pela placa para configuração
const char* AP_PASS = "relogio123";

// Fuso horário POSIX. Brasília/SP/RJ/DF: "<-03>3"  |  Manaus: "<-04>4"
const char* TZ_INFO = "<-03>3";

// Coordenadas para o clima (Open-Meteo, não precisa de chave de API)
const float LATITUDE  = -15.79f;   // Brasília (troque pela sua cidade)
const float LONGITUDE = -47.88f;

const char* HOSTNAME = "relogio";  // página de ajustes em http://relogio.local

const uint32_t WEATHER_INTERVAL_MS = 15UL * 60UL * 1000UL;  // clima a cada 15 min
const int      FULL_REFRESH_EVERY  = 30;   // refresh completo a cada 30 atualizações parciais
const int      DISPLAY_ROTATION    = 0;    // 0..3: gira a imagem do e-paper (2 = 180°)

// ---------- Pinos (ESP32-C3) ----------
// Evite: 5/6 (OLED da placa), 8 (LED da placa), 18/19 (USB).
// 2 e 9 são pinos de boot: só servem para botões (com pull-up), nunca para cargas.
#define EPD_SCK    4    // pino "SCL" do display
#define EPD_MOSI   3    // pino "SDA" do display
#define EPD_CS     7
#define EPD_DC     1
#define EPD_RST    0
#define EPD_BUSY   10
#define OLED_SDA   5
#define OLED_SCL   6
#define LAMP_PIN   20   // MOSFET da lâmpada (ainda não ligado)
#define BUZZER_PIN 21   // alto-falante/buzzer via transistor (ainda não ligado)
#define BTN_LUZ    9    // botão BOOT da própria placa: LUZ (e para o alarme)
#define BTN_OFF    2    // botão externo para o GND: OFF (e para o alarme)

// Brilho da lâmpada por PWM (0–255)
const uint8_t  LAMP_DUTY_LEVEL1 = 204;    // 80%
const uint8_t  LAMP_DUTY_LEVEL2 = 255;    // 100% (também no alarme)
const uint32_t LAMP_PWM_FREQ_HZ = 20000;  // acima do audível

const unsigned long ALARM_MAX_RING_MS = 10UL * 60UL * 1000UL;  // para sozinho após 10 min
const unsigned int  ALARM_TONE_HZ     = 2000;

GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT> display(
    GxEPD2_154_D67(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
U8G2_SSD1306_72X40_ER_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL, OLED_SDA);
WebServer server(80);
Preferences prefs;

// ---------- Estado ----------
struct Weather {
  bool  valid = false;
  float temp = 0;
  int   humidity = 0;
  int   code = 0;
  int   fCode[2] = {0, 0};
  float fMin[2]  = {0, 0};
  float fMax[2]  = {0, 0};
} weather;

struct Settings {
  String  ssid;
  String  pass;
  String  name;
  bool    alarmOn = false;
  uint8_t alarmH  = 6;
  uint8_t alarmM  = 30;
  uint8_t days    = 0x3E;   // bit 0 = domingo ... bit 6 = sábado (padrão: seg a sex)
} cfg;

uint32_t lastWeatherMs = 0;
int      lastMinute    = -1;
int      partialCount  = 0;
bool     screenDirty   = false;   // algo mudou (luz, ajustes): redesenhar já
bool     apMode        = false;   // sem Wi-Fi: rede própria de configuração ativa
bool     oledOk        = false;   // telinha OLED respondeu no I2C
uint32_t lastStaRetryMs = 0;      // última tentativa de voltar à rede da casa (no modo configuração)
String   lastWifiError;           // motivo da última falha de conexão (aparece na página)
String   visibleNetworks;         // redes 2,4 GHz encontradas na última busca (aparece na página)

int           lampLevel       = 0;     // 0 = apagada, 1 = 80%, 2 = 100%
int           lampLevelBefore = 0;
bool          ringing         = false;
unsigned long ringStartMs     = 0;
bool          ringOutputOn    = false;
long          lastTriggerKey  = -1;

// Botões (ficam aqui em cima: o Arduino gera protótipos de funções antes do 1º uso)
struct Button {
  uint8_t pin;
  bool    lastState;
  unsigned long lastChangeMs;
};
Button btnLuz = {BTN_LUZ, HIGH, 0};
Button btnOff = {BTN_OFF, HIGH, 0};

const char* DIAS[]  = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};
const char* MESES[] = {"jan", "fev", "mar", "abr", "mai", "jun",
                       "jul", "ago", "set", "out", "nov", "dez"};

// Códigos WMO do Open-Meteo -> texto curto (fontes GFX não têm acento)
const char* weatherText(int c) {
  if (c == 0) return "Ceu limpo";
  if (c <= 2) return "Parc. nublado";
  if (c == 3) return "Nublado";
  if (c <= 48) return "Neblina";
  if (c <= 57) return "Garoa";
  if (c <= 67) return "Chuva";
  if (c <= 77) return "Neve";
  if (c <= 82) return "Pancadas";
  return "Temporal";
}

// Remove acentos (UTF-8 Latin-1 -> ASCII): as fontes do e-paper não têm acentos
String semAcentos(const String& in) {
  static const char* map = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
  String out;
  for (unsigned int i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    if (c == 0xC3 && i + 1 < in.length()) {
      uint8_t n = (uint8_t)in[i + 1];
      if (n >= 0x80 && n <= 0xBF) {
        out += map[n - 0x80];
        i++;
        continue;
      }
    }
    if (c < 0x80) out += (char)c;
  }
  return out;
}

// ---------- Ajustes salvos ----------
void loadSettings() {
  prefs.begin("relogio", true);
  cfg.ssid    = prefs.getString("ssid", WIFI_SSID);
  cfg.pass    = prefs.getString("pass", WIFI_PASS);
  cfg.name    = prefs.getString("name", "");
  cfg.alarmOn = prefs.getBool("alOn", false);
  cfg.alarmH  = prefs.getUChar("alH", 6);
  cfg.alarmM  = prefs.getUChar("alM", 30);
  cfg.days    = prefs.getUChar("days", 0x3E);
  prefs.end();
}

void saveSettings() {
  prefs.begin("relogio", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("name", cfg.name);
  prefs.putBool("alOn", cfg.alarmOn);
  prefs.putUChar("alH", cfg.alarmH);
  prefs.putUChar("alM", cfg.alarmM);
  prefs.putUChar("days", cfg.days);
  prefs.end();
}

// ---------- Luz ----------
uint8_t dutyForLevel(int level) {
  if (level >= 2) return LAMP_DUTY_LEVEL2;
  return level == 1 ? LAMP_DUTY_LEVEL1 : 0;
}

void lampSetLevel(int level) {
  lampLevel = constrain(level, 0, 2);
  if (!ringing) ledcWrite(LAMP_PIN, dutyForLevel(lampLevel));
  screenDirty = true;
}

// ---------- Alarme ----------
void drawRingingScreen();

void alarmStart() {
  if (ringing) return;
  ringing         = true;
  ringStartMs     = millis();
  ringOutputOn    = false;
  lampLevelBefore = lampLevel;
  Serial.println("Alarme: tocando");
  drawRingingScreen();
}

void alarmStop() {
  if (!ringing) return;
  ringing = false;
  noTone(BUZZER_PIN);
  lampSetLevel(lampLevelBefore);
  Serial.println("Alarme: desligado");
}

// Padrão do toque, em ciclos de 1,6 s: 4 bipes curtos (lâmpada acesa junto) e uma pausa
bool ringPatternOn(unsigned long elapsed) {
  unsigned long t = elapsed % 1600;
  if (t >= 800) return false;
  return (t % 200) < 120;
}

void alarmLoop() {
  if (ringing) {
    unsigned long elapsed = millis() - ringStartMs;
    if (elapsed > ALARM_MAX_RING_MS) {
      alarmStop();
      return;
    }
    bool on = ringPatternOn(elapsed);
    if (on != ringOutputOn) {
      ringOutputOn = on;
      ledcWrite(LAMP_PIN, on ? LAMP_DUTY_LEVEL2 : 0);
      if (on) tone(BUZZER_PIN, ALARM_TONE_HZ);
      else    noTone(BUZZER_PIN);
    }
    return;
  }

  if (!cfg.alarmOn) return;
  struct tm t;
  if (!getLocalTime(&t, 0)) return;
  if (!(cfg.days & (1 << t.tm_wday))) return;
  if (t.tm_hour == cfg.alarmH && t.tm_min == cfg.alarmM) {
    long key = (long)t.tm_yday * 1440 + t.tm_hour * 60 + t.tm_min;
    if (key != lastTriggerKey) {
      lastTriggerKey = key;
      alarmStart();
    }
  }
}

// ---------- Botões ----------
// LUZ: apagada -> 80% -> 100%. OFF: apaga. Qualquer um dos dois para o alarme.
bool buttonPressed(Button& b) {
  bool s = digitalRead(b.pin);
  if (s != b.lastState && millis() - b.lastChangeMs > 40) {
    b.lastState = s;
    b.lastChangeMs = millis();
    return s == LOW;   // borda de descida = apertou
  }
  return false;
}

void handleButtons() {
  bool luz = buttonPressed(btnLuz);
  bool off = buttonPressed(btnOff);
  if (!luz && !off) return;
  if (ringing) {
    alarmStop();
    return;
  }
  if (luz) lampSetLevel(lampLevel < 2 ? lampLevel + 1 : 2);
  if (off) lampSetLevel(0);
}

// ---------- Rede ----------
// Lista as redes que a placa enxerga (só 2,4 GHz) e diz se a rede cadastrada está entre elas
void scanNetworks() {
  int n = WiFi.scanNetworks();
  visibleNetworks = "";
  bool found = false;
  Serial.printf("Redes encontradas: %d\n", n);
  for (int i = 0; i < n && i < 15; i++) {
    String ssid = WiFi.SSID(i);
    Serial.printf("  %-32s sinal %d dBm  canal %d\n", ssid.c_str(), WiFi.RSSI(i), WiFi.channel(i));
    visibleNetworks += ssid + " (" + String(WiFi.RSSI(i)) + " dBm)\n";
    if (ssid == cfg.ssid) found = true;
  }
  WiFi.scanDelete();
  if (cfg.ssid.length() > 0 && !found) {
    lastWifiError = "a rede \"" + cfg.ssid + "\" nao apareceu na busca (5 GHz? longe? nome errado?)";
    Serial.println("ATENCAO: " + lastWifiError);
  }
}

void onWifiDisconnected(WiFiEvent_t event, WiFiEventInfo_t info) {
  uint8_t reason = info.wifi_sta_disconnected.reason;
  if (reason == WIFI_REASON_ASSOC_LEAVE) return;   // desconexão pedida pelo próprio código
  lastWifiError = String(reason) + " - " + WiFi.disconnectReasonName((wifi_err_reason_t)reason);
  Serial.printf("Wi-Fi caiu/falhou: motivo %s\n", lastWifiError.c_str());
}

void connectWiFi() {
  WiFi.setHostname(HOSTNAME);
  WiFi.onEvent(onWifiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (cfg.ssid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    scanNetworks();
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
    // As placas C3 "mini" têm antena pequena e mal ajustada: em potência alta muitas não
    // conseguem conectar no roteador. 8,5 dBm resolve na maioria delas.
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    Serial.printf("Conectando a \"%s\"", cfg.ssid.c_str());
    for (int i = 0; i < 60 && WiFi.status() != WL_CONNECTED; i++) {
      delay(250);
      Serial.print('.');
    }
    Serial.println(WiFi.status() == WL_CONNECTED ? " OK" : " falhou");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
    return;
  }
  startConfigAP();
}

// Rede de configuração estável: enquanto ela existe, a placa não fica tentando a rede da casa
// (as tentativas fazem o rádio trocar de canal e a rede some da lista do computador).
void startConfigAP() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  apMode = true;
  lastStaRetryMs = millis();
  Serial.printf("Rede de configuracao: %s / %s -> http://%s\n", AP_SSID, AP_PASS,
                WiFi.softAPIP().toString().c_str());
}

// No modo configuração, tenta a rede da casa de novo a cada 2 min, só se ninguém estiver
// conectado na rede de configuração (para não derrubar quem está ajustando pelo celular/PC)
void retryHomeWifi() {
  if (!apMode || cfg.ssid.length() == 0) return;
  if (millis() - lastStaRetryMs < 120000UL) return;
  lastStaRetryMs = millis();
  if (WiFi.softAPgetStationNum() > 0) return;

  Serial.println("Tentando de novo a rede cadastrada...");
  WiFi.mode(WIFI_AP_STA);
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    delay(250);
    server.handleClient();
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("  nao conectou; volta para a rede de configuracao");
    startConfigAP();
  }
}

void updateWeather() {
  if (WiFi.status() != WL_CONNECTED) return;

  char url[320];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,relative_humidity_2m,weather_code"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=3&timezone=auto",
           LATITUDE, LONGITUDE);

  WiFiClientSecure client;
  client.setInsecure();  // simplificação: não valida o certificado
  HTTPClient http;
  http.useHTTP10(true);  // evita resposta "chunked", que o ArduinoJson não lê pelo stream
  http.setTimeout(10000);
  if (!http.begin(client, url)) return;

  int status = http.GET();
  if (status == 200) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getStream());
    if (err) {
      Serial.printf("Clima: JSON invalido (%s)\n", err.c_str());
    } else {
      weather.temp     = doc["current"]["temperature_2m"];
      weather.humidity = doc["current"]["relative_humidity_2m"];
      weather.code     = doc["current"]["weather_code"];
      for (int i = 0; i < 2; i++) {     // índice 1 = amanhã, 2 = depois de amanhã
        weather.fCode[i] = doc["daily"]["weather_code"][i + 1];
        weather.fMax[i]  = doc["daily"]["temperature_2m_max"][i + 1];
        weather.fMin[i]  = doc["daily"]["temperature_2m_min"][i + 1];
      }
      weather.valid = true;
      Serial.printf("Clima: %.1f C, umid %d%%, codigo %d\n", weather.temp, weather.humidity, weather.code);
    }
  } else {
    Serial.printf("Clima: HTTP %d (%s)\n", status, http.errorToString(status).c_str());
  }
  http.end();
}

// ---------- Desenho no e-paper ----------
void printCentered(const char* txt, int y) {
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(txt, 0, y, &x1, &y1, &w, &h);
  display.setCursor((display.width() - w) / 2 - x1, y);
  display.print(txt);
}

// As fontes GFX não têm "°": desenha um pequeno círculo
void drawDegree(int x, int y, int r) {
  display.drawCircle(x + r, y + r, r, GxEPD_BLACK);
}

const char* greetingFor(int hour) {
  if (hour >= 5 && hour < 12) return "Bom dia";
  if (hour >= 12 && hour < 18) return "Boa tarde";
  return "Boa noite";
}

// Layout 200x200:
//   0-24     saudação
//   28-80    hora
//   82-100   data
//   104-150  tempo atual (temperatura | descrição + umidade)
//   152-172  previsão de amanhã e depois
//   176-200  alarme | luz
void drawClockScreen(const struct tm& t) {
  char buf[40];

  // Saudação
  display.setFont(&FreeSansBold9pt7b);
  String greet = String(greetingFor(t.tm_hour));
  String name = semAcentos(cfg.name);
  if (name.length() > 0) greet += ", " + name;
  greet += "!";
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(greet, 0, 0, &x1, &y1, &w, &h);
  while (w > 192 && greet.length() > 2) {      // encurta nomes longos
    greet.remove(greet.length() - 2, 1);
    display.getTextBounds(greet, 0, 0, &x1, &y1, &w, &h);
  }
  printCentered(greet.c_str(), 17);
  display.drawFastHLine(0, 24, 200, GxEPD_BLACK);

  // Hora
  display.setFont(&FreeSansBold24pt7b);
  snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
  printCentered(buf, 72);

  // Data
  display.setFont(&FreeSans9pt7b);
  snprintf(buf, sizeof(buf), "%s, %02d de %s", DIAS[t.tm_wday], t.tm_mday, MESES[t.tm_mon]);
  printCentered(buf, 96);
  display.drawFastHLine(0, 104, 200, GxEPD_BLACK);

  // Tempo atual
  if (weather.valid) {
    display.setFont(&FreeSansBold18pt7b);
    snprintf(buf, sizeof(buf), "%.0f", weather.temp);
    display.setCursor(4, 142);
    display.print(buf);
    int16_t cx = display.getCursorX();
    drawDegree(cx + 2, 118, 4);
    display.setCursor(cx + 12, 142);
    display.print("C");

    display.setFont(&FreeSans9pt7b);
    display.setCursor(104, 124);
    display.print(weatherText(weather.code));
    display.setCursor(104, 144);
    snprintf(buf, sizeof(buf), "Umid %d%%", weather.humidity);
    display.print(buf);

    // Previsão: amanhã e depois
    display.drawFastHLine(0, 152, 200, GxEPD_BLACK);
    for (int i = 0; i < 2; i++) {
      int wday = (t.tm_wday + 1 + i) % 7;
      snprintf(buf, sizeof(buf), "%s %.0f/%.0f", DIAS[wday], weather.fMin[i], weather.fMax[i]);
      display.setCursor(4 + i * 100, 168);
      display.print(buf);
    }
  } else {
    display.setFont(&FreeSans9pt7b);
    printCentered(WiFi.status() == WL_CONNECTED ? "Buscando clima..." : "Sem Wi-Fi", 140);
  }

  // Alarme e luz
  display.drawFastHLine(0, 176, 200, GxEPD_BLACK);
  display.setFont(&FreeSans9pt7b);
  display.setCursor(4, 194);
  if (cfg.alarmOn) {
    snprintf(buf, sizeof(buf), "Alarme %02d:%02d", cfg.alarmH, cfg.alarmM);
  } else {
    snprintf(buf, sizeof(buf), "Alarme desl.");
  }
  display.print(buf);
  const char* luz[] = {"Luz off", "Luz 80%", "Luz 100%"};
  display.getTextBounds(luz[lampLevel], 0, 0, &x1, &y1, &w, &h);
  display.setCursor(196 - w - x1, 194);
  display.print(luz[lampLevel]);
}

void renderClock(bool full) {
  struct tm t;
  bool hasTime = getLocalTime(&t, 100);

  if (full) display.setFullWindow();
  else      display.setPartialWindow(0, 0, display.width(), display.height());

  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    if (hasTime) {
      drawClockScreen(t);
    } else {
      display.setFont(&FreeSansBold9pt7b);
      if (apMode && WiFi.status() != WL_CONNECTED) {
        printCentered("Configurar Wi-Fi", 50);
        display.setFont(&FreeSans9pt7b);
        printCentered("Conecte na rede", 85);
        printCentered(AP_SSID, 107);
        printCentered("senha relogio123", 129);
        printCentered("e abra 192.168.4.1", 160);
      } else {
        printCentered("Sem hora", 80);
        display.setFont(&FreeSans9pt7b);
        printCentered(WiFi.status() == WL_CONNECTED ? "aguardando NTP" : "Wi-Fi sem conexao", 110);
      }
    }
  } while (display.nextPage());
  display.powerOff();   // desliga a alta tensão do painel (mantém a RAM p/ o próximo parcial)

  if (hasTime) lastMinute = t.tm_min;
  screenDirty = false;
  Serial.printf("Tela: %s, %s\n", full ? "completa" : "parcial", hasTime ? "com hora" : "SEM hora");
}

void drawRingingScreen() {
  char buf[8];
  display.setPartialWindow(0, 0, display.width(), display.height());
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setFont(&FreeSansBold18pt7b);
    printCentered("ALARME", 60);
    display.setFont(&FreeSansBold24pt7b);
    snprintf(buf, sizeof(buf), "%02d:%02d", cfg.alarmH, cfg.alarmM);
    printCentered(buf, 120);
    display.setFont(&FreeSans9pt7b);
    printCentered("Aperte um botao", 170);
  } while (display.nextPage());
  display.powerOff();
}

// ---------- Telinha OLED da placa: endereço da página de ajustes ----------
void updateOled() {
  if (!oledOk) return;
  oled.clearBuffer();
  struct tm t;
  oled.setFont(u8g2_font_6x10_tr);
  if (getLocalTime(&t, 0)) {
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    oled.drawStr(0, 10, buf);
  }
  oled.setFont(u8g2_font_4x6_tr);
  if (WiFi.status() == WL_CONNECTED) {
    oled.drawStr(0, 22, "Ajustes em:");
    oled.drawStr(0, 30, WiFi.localIP().toString().c_str());
    oled.drawStr(0, 38, "relogio.local");
  } else if (apMode) {
    oled.drawStr(0, 22, AP_SSID);
    oled.drawStr(0, 30, AP_PASS);
    oled.drawStr(0, 38, WiFi.softAPIP().toString().c_str());
  } else {
    oled.drawStr(0, 26, "Sem Wi-Fi");
  }
  oled.sendBuffer();
}

// ---------- Página de ajustes ----------
String htmlEscape(const String& s) {
  String o;
  for (unsigned int i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

void handleRoot() {
  static const char* DIAS_LONGOS[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sáb"};
  static const char* LUZ_TXT[] = {"apagada", "80%", "100%"};
  char hhmm[6];
  snprintf(hhmm, sizeof(hhmm), "%02d:%02d", cfg.alarmH, cfg.alarmM);

  String p;
  p.reserve(3000);
  p += F("<!DOCTYPE html><html lang='pt-BR'><head><meta charset='utf-8'>"
         "<meta name='viewport' content='width=device-width,initial-scale=1'>"
         "<title>Relógio</title><style>"
         "body{font-family:system-ui,sans-serif;max-width:420px;margin:16px auto;padding:0 16px;"
         "background:#f5f5f2;color:#222}"
         "h1{font-size:1.4em}fieldset{border:1px solid #ccc;border-radius:8px;margin:0 0 16px;padding:12px}"
         "legend{font-weight:600}label{display:block;margin:6px 0}"
         "input[type=text],input[type=password],input[type=time]{font-size:1.1em;padding:6px;width:100%;box-sizing:border-box}"
         ".dias label{display:inline-block;margin-right:10px}"
         "button{font-size:1em;padding:10px 14px;margin:4px 4px 0 0;border-radius:6px;border:1px solid #888;"
         "background:#fff}button.p{background:#2563eb;color:#fff;border-color:#2563eb}"
         "</style></head><body><h1>Relógio da luminária</h1>");

  p += F("<form method='post' action='/wifi'><fieldset><legend>Wi-Fi</legend><p>");
  if (WiFi.status() == WL_CONNECTED) {
    p += F("Conectado a <b>");
    p += htmlEscape(cfg.ssid);
    p += F("</b>");
  } else {
    p += F("<b>Sem conexão.</b> Use uma rede de 2,4 GHz.");
    if (lastWifiError.length() > 0) {
      p += F("<br>Última falha: ");
      p += htmlEscape(lastWifiError);
    }
    if (visibleNetworks.length() > 0) {
      p += F("<br>Redes que a placa enxerga:<pre>");
      p += htmlEscape(visibleNetworks);
      p += F("</pre>");
    }
  }
  p += F("</p><label>Rede <input type='text' name='ssid' maxlength='32' value='");
  p += htmlEscape(cfg.ssid);
  p += F("'></label><label>Senha <input type='password' name='pass' maxlength='64' "
         "placeholder='(deixe vazio para manter)'></label>"
         "<button type='submit'>Salvar e reiniciar</button></fieldset></form>");

  p += F("<fieldset><legend>Luz</legend><p>Agora: <b>");
  p += LUZ_TXT[lampLevel];
  p += F("</b></p><form method='post' action='/luz'>"
         "<button name='n' value='0'>Apagar</button>"
         "<button name='n' value='1'>80%</button>"
         "<button name='n' value='2'>100%</button></form></fieldset>");

  p += F("<form method='post' action='/salvar'><fieldset><legend>Saudação</legend>"
         "<label>Seu nome <input type='text' name='nome' maxlength='20' value='");
  p += htmlEscape(cfg.name);
  p += F("'></label></fieldset><fieldset><legend>Alarme</legend><label><input type='checkbox' name='on'");
  if (cfg.alarmOn) p += F(" checked");
  p += F("> Ativado</label><label>Horário <input type='time' name='hora' value='");
  p += hhmm;
  p += F("'></label><div class='dias'>");
  for (int d = 0; d < 7; d++) {
    p += F("<label><input type='checkbox' name='d");
    p += d;
    p += "'";
    if (cfg.days & (1 << d)) p += F(" checked");
    p += "> ";
    p += DIAS_LONGOS[d];
    p += F("</label>");
  }
  p += F("</div></fieldset><button class='p' type='submit'>Salvar</button></form>"
         "<form method='post' action='/testar'><button>Testar alarme</button></form>"
         "</body></html>");
  server.send(200, "text/html; charset=utf-8", p);
}

void redirectHome() {
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSave() {
  cfg.name = server.arg("nome");
  cfg.name.trim();
  if (cfg.name.length() > 20) cfg.name = cfg.name.substring(0, 20);
  cfg.alarmOn = server.hasArg("on");
  String hora = server.arg("hora");   // "HH:MM"
  if (hora.length() >= 5) {
    cfg.alarmH = constrain(hora.substring(0, 2).toInt(), 0, 23);
    cfg.alarmM = constrain(hora.substring(3, 5).toInt(), 0, 59);
  }
  cfg.days = 0;
  for (int d = 0; d < 7; d++) {
    if (server.hasArg(String("d") + d)) cfg.days |= (1 << d);
  }
  saveSettings();
  screenDirty = true;
  redirectHome();
}

void handleWifi() {
  String ssid = server.arg("ssid");
  ssid.trim();
  if (ssid.length() == 0) {
    redirectHome();
    return;
  }
  if (ssid != cfg.ssid || server.arg("pass").length() > 0) cfg.pass = server.arg("pass");
  cfg.ssid = ssid;
  saveSettings();
  server.send(200, "text/html; charset=utf-8",
              "<!DOCTYPE html><meta charset='utf-8'><meta name='viewport' content='width=device-width'>"
              "<p style='font-family:sans-serif'>Salvo. O relógio vai reiniciar e conectar em <b>" +
              htmlEscape(ssid) + "</b>. Depois abra o endereço que aparece na telinha da placa "
              "(ou http://relogio.local).</p>");
  delay(1500);
  ESP.restart();
}

void handleLamp() {
  lampSetLevel(server.arg("n").toInt());
  redirectHome();
}

void handleTest() {
  alarmStart();
  redirectHome();
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  delay(1500);  // dá tempo de abrir o Monitor Serial (USB nativa)
  Serial.println("\n== Relogio C3 ==");

  pinMode(BTN_LUZ, INPUT_PULLUP);
  pinMode(BTN_OFF, INPUT_PULLUP);
  ledcAttach(LAMP_PIN, LAMP_PWM_FREQ_HZ, 8);
  ledcWrite(LAMP_PIN, 0);

  loadSettings();

  // Telinha OLED: só usa se ela responder no I2C (evita a enxurrada de erros "i2c transmit failed")
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.beginTransmission(0x3C);
  oledOk = (Wire.endTransmission() == 0);
  Serial.println(oledOk ? "OLED: OK" : "OLED: nao encontrado (segue sem a telinha)");
  if (oledOk) {
    oled.begin();
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 12, "Iniciando");
    oled.sendBuffer();
  }

  // Pinos de controle do e-paper como saída antes do init (evita os avisos "IO x is not set as GPIO")
  pinMode(EPD_CS, OUTPUT);
  digitalWrite(EPD_CS, HIGH);
  pinMode(EPD_DC, OUTPUT);
  pinMode(EPD_RST, OUTPUT);
  digitalWrite(EPD_RST, HIGH);
  SPI.begin(EPD_SCK, -1, EPD_MOSI, -1);   // CS controlado pela biblioteca, não pelo SPI
  display.init(115200, true, 2, false);  // reset curto (2 ms) recomendado p/ módulos WeAct
  display.setRotation(DISPLAY_ROTATION);
  display.setTextColor(GxEPD_BLACK);

  connectWiFi();
  configTzTime(TZ_INFO, "pool.ntp.org", "a.ntp.br");
  struct tm t;
  for (int i = 0; i < 20 && !getLocalTime(&t, 500); i++) {}
  Serial.println(getLocalTime(&t, 100) ? "NTP: OK" : "NTP: falhou");

  if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/salvar", HTTP_POST, handleSave);
  server.on("/luz", HTTP_POST, handleLamp);
  server.on("/wifi", HTTP_POST, handleWifi);
  server.on("/testar", HTTP_POST, handleTest);
  server.begin();

  updateWeather();
  lastWeatherMs = millis();
  updateOled();
  renderClock(true);
}

void loop() {
  server.handleClient();

  // Estava sem rede e a rede cadastrada voltou: desliga a rede de configuração
  retryHomeWifi();
  if (apMode && WiFi.status() == WL_CONNECTED) {
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    apMode = false;
    Serial.printf("Conectado! IP: %s\n", WiFi.localIP().toString().c_str());
    screenDirty = true;
    updateOled();
  }
  handleButtons();
  alarmLoop();

  // Sem dados de clima ainda: tenta de novo a cada 1 min em vez de esperar 15 min
  uint32_t interval = weather.valid ? WEATHER_INTERVAL_MS : 60UL * 1000UL;
  if (!ringing && millis() - lastWeatherMs > interval) {
    updateWeather();
    lastWeatherMs = millis();
    screenDirty = true;
  }

  if (!ringing) {
    struct tm t;
    bool hasTime = getLocalTime(&t, 0);
    bool newMinute = hasTime && t.tm_min != lastMinute;
    if (newMinute || screenDirty) {
      // Refresh completo periodicamente (e à meia-noite) para limpar "fantasmas"
      bool full = false;
      if (newMinute) {
        full = ++partialCount >= FULL_REFRESH_EVERY || (t.tm_hour == 0 && t.tm_min == 0);
        if (full) partialCount = 0;
        updateOled();
      }
      renderClock(full);
    }
  }

  delay(10);
}
