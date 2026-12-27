#include "net.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_http_server.h>
#include <lwip/sockets.h>

#include "app.h"
#include "web_page.h"

static const char AP_SSID[] = "ESP32-CVBS", AP_PASS[] = "cvbs1234", HOST[] = "cvbs";
static httpd_handle_t server;
static uint32_t staSince;
static bool apMode;

// ----------------------------------------------------------------- WebSocket
static void wsReply(void *ctx, const char *line);
struct WsClient {
  int fd = -1;
  PacketParser parser{wsReply, this};
};
static WsClient clients[4];
static uint8_t rx[2048];

struct WsOut {
  int fd;
  size_t len;
  char text[1];
};

static void wsReply(void *ctx, const char *line) {
  const int fd = ((WsClient *)ctx)->fd;
  const size_t n = strlen(line);
  WsOut *o = fd < 0 ? nullptr : (WsOut *)malloc(sizeof(WsOut) + n);
  if (!o) return;
  o->fd = fd;
  o->len = n;
  memcpy(o->text, line, n + 1);
  // Send from the server task: the decoder task must not interleave with it.
  if (httpd_queue_work(server, [](void *p) {
        WsOut *o = (WsOut *)p;
        httpd_ws_frame_t f = {};
        f.final = true;
        f.type = HTTPD_WS_TYPE_TEXT;
        f.payload = (uint8_t *)o->text;
        f.len = o->len;
        httpd_ws_send_frame_async(server, o->fd, &f);
        free(o);
      }, o) != ESP_OK)
    free(o);
}

static esp_err_t wsHandler(httpd_req_t *r) {
  const int fd = httpd_req_to_sockfd(r);
  if (r->method == HTTP_GET) {                  // handshake finished
    for (WsClient &c : clients)
      if (c.fd < 0) {
        c.fd = fd;
        c.parser.reset();
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        return ESP_OK;
      }
    return ESP_FAIL;
  }
  httpd_ws_frame_t f = {};
  esp_err_t e = httpd_ws_recv_frame(r, &f, 0);  // length first
  if (e != ESP_OK) return e;
  if (f.len > sizeof rx) return ESP_FAIL;       // clients split into 2 KB pieces
  f.payload = rx;
  if (f.len && (e = httpd_ws_recv_frame(r, &f, sizeof rx)) != ESP_OK) return e;
  if (f.type != HTTPD_WS_TYPE_BINARY && f.type != HTTPD_WS_TYPE_TEXT && f.type != HTTPD_WS_TYPE_CONTINUE)
    return ESP_OK;
  for (WsClient &c : clients)
    if (c.fd == fd) c.parser.feed(rx, f.len, millis());
  return ESP_OK;
}

static void onClose(httpd_handle_t, int fd) {
  for (WsClient &c : clients)
    if (c.fd == fd) {
      c.fd = -1;
      c.parser.reset();
    }
  close(fd);
}

// ---------------------------------------------------------------- plain HTTP
static esp_err_t pageHandler(httpd_req_t *r) {
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
  return httpd_resp_send(r, (const char *)kIndexGz, sizeof kIndexGz);
}

static esp_err_t sendCommand(httpd_req_t *r, const char *cmd) {
  char *out = (char *)malloc(1600);
  if (!out) return httpd_resp_send_500(r);
  platLock();
  appCommand(cmd, out, 1600);
  platUnlock();
  httpd_resp_set_type(r, "application/json");
  const esp_err_t e = httpd_resp_sendstr(r, out);
  free(out);
  return e;
}
static esp_err_t infoHandler(httpd_req_t *r) { return sendCommand(r, "info"); }

// Receives into rx, at most n bytes; <= 0 when the connection is gone.
static int readSome(httpd_req_t *r, size_t n) {
  for (int tries = 0; tries < 3; tries++) {
    const int k = httpd_req_recv(r, (char *)rx, n < sizeof rx ? n : sizeof rx);
    if (k != HTTPD_SOCK_ERR_TIMEOUT) return k;
  }
  return -1;
}

static esp_err_t cmdHandler(httpd_req_t *r) {   // curl -d "std ntsc" http://ip/cmd
  char cmd[200];
  if (r->content_len >= sizeof cmd) return ESP_FAIL;
  for (size_t at = 0; at < r->content_len;) {
    const int k = readSome(r, r->content_len - at);
    if (k <= 0) return ESP_FAIL;
    memcpy(cmd + at, rx, k);
    at += k;
  }
  cmd[r->content_len] = 0;
  cmd[strcspn(cmd, "\r\n")] = 0;
  return sendCommand(r, cmd);
}

static esp_err_t frameHandler(httpd_req_t *r) { // curl --data-binary @x.jpg http://ip/frame
  if (r->content_len > platSlotSize())
    return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "JPEG too big, see maxjpeg in /info");
  FrameSlot *s = platGetSlot();
  if (!s) return httpd_resp_send_err(r, HTTPD_408_REQ_TIMEOUT, "busy");
  for (size_t at = 0; at < r->content_len;) {
    const int k = readSome(r, r->content_len - at);
    if (k <= 0) {
      platReleaseSlot(s);
      return ESP_FAIL;
    }
    slotWrite(s, at, rx, k);
    at += k;
  }
  s->len = r->content_len;
  s->reply = nullptr;
  platSubmit(s);
  return httpd_resp_sendstr(r, "ok\n");
}

static void startServer() {
  httpd_config_t c = HTTPD_DEFAULT_CONFIG();
  c.core_id = 0;                                // core 1 renders the video
  c.stack_size = 6144;
  c.max_open_sockets = 5;
  c.lru_purge_enable = true;
  c.close_fn = onClose;
  if (httpd_start(&server, &c) != ESP_OK) return;
  static const httpd_uri_t uris[] = {
      {"/", HTTP_GET, pageHandler, nullptr, false, false, nullptr},
      {"/info", HTTP_GET, infoHandler, nullptr, false, false, nullptr},
      {"/cmd", HTTP_POST, cmdHandler, nullptr, false, false, nullptr},
      {"/frame", HTTP_POST, frameHandler, nullptr, false, false, nullptr},
      {"/ws", HTTP_GET, wsHandler, nullptr, true, false, nullptr},
  };
  for (const httpd_uri_t &u : uris) httpd_register_uri_handler(server, &u);
}

// ---------------------------------------------------------------------- WiFi
static void startAp() {
  apMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
}

void netBegin() {
  Preferences p;
  p.begin("cvbs", true);
  const String ssid = p.getString("ssid", ""), pass = p.getString("pass", "");
  p.end();
  WiFi.persistent(false);
  if (ssid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(HOST);
    WiFi.begin(ssid.c_str(), pass.c_str());
    staSince = millis();
  } else {
    startAp();
  }
  WiFi.setSleep(false);                         // latency matters more than power
  MDNS.begin(HOST);
  startServer();
}

void netTick() {
  static uint32_t last;
  if (apMode || millis() - last < 500) return;
  last = millis();
  static bool was;
  const bool up = WiFi.status() == WL_CONNECTED;
  if (up && !was) Serial.printf("{\"type\":\"wifi\",\"ip\":\"%s\"}\n", WiFi.localIP().toString().c_str());
  if (up) staSince = millis();
  was = up;
  // Network not found at boot: fall back to our own access point.
  if (!up && millis() - staSince > 20000) {
    WiFi.disconnect(true);
    startAp();
    WiFi.setSleep(false);
    Serial.println("{\"type\":\"wifi\",\"ip\":\"192.168.4.1\",\"ap\":true}");
  }
}

void netInfo(char *out, size_t n) {
  snprintf(out, n, ",\"wifi\":\"%s\",\"ip\":\"%s\"", apMode ? AP_SSID : WiFi.SSID().c_str(),
           (apMode ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str());
}

void netSetWifi(const char *ssid, const char *pass) {
  Preferences p;
  p.begin("cvbs", false);
  p.putString("ssid", ssid);
  p.putString("pass", pass);
  p.end();
}
