#include "social_fetcher.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <mbedtls/x509.h>

#include <time.h>
#include <algorithm>
#include <vector>

#include "../config.h"
#include "../display/fs_littlefs.h"
#include "../settings/settings_store.h"
#include "account_store.h"
#include "platform_store.h"
#include "tls_ca_cert.h"

// NOTE(api): These call the companion-API contract implemented in server/
// (see AGENTS.md); the YouTube + Twitch fetchers live there. On-device
// behaviour degrades gracefully: a failed call leaves the account marked
// not-fresh and the UI shows "—", or keeps the last good count if it has one.

namespace {

// One TLS connection is kept open and reused: a handshake costs one to two
// seconds and ~40 KB of heap, and a refresh makes a request per account.
WiFiClientSecure g_client;
HTTPClient g_http;
bool   g_ready = false;
size_t g_rootCa = 0;            // index into API_ROOT_CAS currently trusted
bool   g_certRejected = false;  // last connect failed on certificate checks

void prepareTransport() {
  if (g_ready) return;
  // Certificates cannot be checked before the clock is set.
  uint32_t started = millis();
  while (time(nullptr) < 1704067200 && millis() - started < 10000) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (time(nullptr) < 1704067200) log_w("[tls] clock not synchronized");
  g_client.setCACert(API_ROOT_CAS[g_rootCa].pem);
  g_http.setTimeout(10000);
  g_http.setReuse(true);
  g_http.setUserAgent(cfg::API_USER_AGENT);
  g_ready = true;
}

void dropConnection() {
  g_http.setReuse(false);
  g_http.end();
  g_client.stop();
  g_http.setReuse(true);
}

// True when the last connect failed because the server's certificate does not
// chain to the root we trust. lastError() keeps its old value when the name
// lookup fails, so rule that out first.
bool certificateRejected() {
  String url(cfg::API_BASE);
  int from = url.indexOf("//") + 2;
  IPAddress ip;
  if (!WiFi.hostByName(url.substring(from, url.indexOf('/', from)).c_str(), ip)) return false;
  char text[8];
  return g_client.lastError(text, sizeof(text)) == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
}

// GET, returning the HTTP status or a negative HTTPClient error. Reconnects
// once when the kept-alive socket turns out stale, and tries the other trusted
// roots when the certificate does not verify.
int startGet(const String& url, const String& token) {
  prepareTransport();
  size_t rootsTried = 0;
  bool staleRetried = false;
  for (;;) {
    bool reused = g_client.connected();
    if (!g_http.begin(g_client, url)) return HTTPC_ERROR_CONNECTION_REFUSED;
    g_http.useHTTP10(false);
    g_http.setReuse(true);
    g_http.addHeader("Accept-Encoding", "identity");  // avoid gzip/deflate
    if (token.length()) g_http.addHeader("Authorization", String("Bearer ") + token);

    int code = g_http.GET();
    log_i("[http] %s %s -> %d", reused ? "reuse" : "connect", url.c_str(), code);
    if (code > 0) {
      g_certRejected = false;
      return code;
    }
    if (reused) {
      if (staleRetried) return code;
      staleRetried = true;
      dropConnection();
      continue;
    }
    g_certRejected = certificateRejected();
    if (!g_certRejected || ++rootsTried >= API_ROOT_CA_COUNT) return code;
    log_w("[tls] certificate not signed under %s", API_ROOT_CAS[g_rootCa].name);
    dropConnection();
    g_rootCa = (g_rootCa + 1) % API_ROOT_CA_COUNT;
    g_client.setCACert(API_ROOT_CAS[g_rootCa].pem);
  }
}

// Returns the HTTP status (200 = parsed into `doc`), or a negative error.
int fetchAndParse(const String& url, const String& token,
                  const JsonDocument& filter, JsonDocument& doc) {
  int code = startGet(url, token);
  if (code != 200) {
    log_w("HTTP %d %s", code, url.c_str());
    dropConnection();   // do not leave an unread error body on the connection
    return code;
  }
  DeserializationError err;
  if (g_http.getSize() >= 0) {
    err = deserializeJson(doc, g_http.getStream(), DeserializationOption::Filter(filter));
  } else {
    // Chunked: only getString() decodes it. Bodies are a few KB at most.
    String body = g_http.getString();
    err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  }
  if (err) {
    log_w("json parse: %s", err.c_str());
    dropConnection();
    return HTTPC_ERROR_READ_TIMEOUT;
  }
  g_http.end();
  return 200;
}

// What the status bar says about a failed request.
String problemText(int code) {
  if (code < 0) return g_certRejected ? "cert error" : "no server";
  if (code == 401 || code == 403) return "token refused";
  return String("HTTP ") + code;
}

String iconPath(const String& platform) {
  return String("/icons/") + platform + ".png";
}

// GET /icon/{platform}?size=48 -> small PNG cached at /icons/<platform>.png.
// Only fetched when not already cached. Mirrors the stock-ticker logo path:
// body buffered in RAM, FS guard held only across the quick write + rename.
bool fetchIcon(const String& platform, const String& token) {
  String path = iconPath(platform);
  {
    fs_littlefs::Guard g;
    if (LittleFS.exists(path)) return true;
  }

  String url = String(cfg::API_BASE) + "/icon/" + platform + "?size=48";
  int code = startGet(url, token);
  static constexpr int kMax = 65536;
  int expected = code == 200 ? g_http.getSize() : -1;
  if (expected < 8 || expected > kMax) { dropConnection(); return false; }

  std::vector<uint8_t> body;
  body.reserve((size_t)expected);
  WiFiClient* stream = g_http.getStreamPtr();
  uint8_t buf[512];
  bool ok = true;
  uint32_t lastData = millis();
  while (body.size() < (size_t)expected && millis() - lastData < 10000) {
    int avail = stream->available();
    if (!avail) { vTaskDelay(pdMS_TO_TICKS(2)); continue; }
    size_t want = min((size_t)avail, min(sizeof(buf), (size_t)expected - body.size()));
    int got = stream->readBytes(buf, want);
    if (got <= 0) break;
    lastData = millis();
    body.insert(body.end(), buf, buf + got);
  }
  if (body.size() != (size_t)expected) { dropConnection(); return false; }
  g_http.end();
  const uint8_t* s = body.data();
  if (!(s[0] == 0x89 && s[1] == 'P' && s[2] == 'N' && s[3] == 'G')) return false;

  String tmp = path + ".tmp";
  {
    fs_littlefs::Guard g;
    size_t total = LittleFS.totalBytes();
    size_t used  = LittleFS.usedBytes();
    size_t free_ = (total > used) ? (total - used) : 0;
    if (free_ < body.size() + 8192) {
      log_w("[icon] %s skip (fs full)", platform.c_str());
      return false;
    }
    LittleFS.mkdir("/icons");
    LittleFS.remove(tmp);
    File f = LittleFS.open(tmp, "w");
    if (!f) return false;
    size_t wrote = f.write(body.data(), body.size());
    f.close();
    if (wrote != body.size()) { LittleFS.remove(tmp); return false; }
    LittleFS.remove(path);
    ok = LittleFS.rename(tmp, path);
    if (!ok) LittleFS.remove(tmp);
  }
  return ok;
}

}  // namespace

namespace fetcher {

bool fetchPlatforms(SettingsStore& settings, PlatformStore& platforms) {
  String token = settings.apiKey();
  JsonDocument filter;
  JsonObject el = filter.add<JsonObject>();
  el["id"] = true;
  el["name"] = true;
  el["color"] = true;
  el["icon_url"] = true;
  el["handle_hint"] = true;

  String url = String(cfg::API_BASE) + "/platforms";
  JsonDocument doc;
  int code = fetchAndParse(url, token, filter, doc);
  if (code != 200) return false;

  JsonArrayConst arr = doc.as<JsonArrayConst>();
  if (arr.isNull()) return false;
  std::vector<PlatformMeta> out;
  for (JsonObjectConst o : arr) {
    PlatformMeta m;
    m.id         = (const char*)(o["id"] | "");
    m.name       = (const char*)(o["name"] | "");
    m.color      = (const char*)(o["color"] | "");
    m.iconUrl    = (const char*)(o["icon_url"] | "");
    m.handleHint = (const char*)(o["handle_hint"] | "");
    if (m.id.length()) out.push_back(m);
  }
  if (out.empty()) return false;
  platforms.setPlatforms(std::move(out));
  log_i("[platforms] %u discovered", (unsigned)platforms.snapshot().size());
  return true;
}

bool fetchAccounts(SettingsStore& settings, AccountStore& store,
                   PlatformStore& platforms) {
  auto accts = settings.accounts();
  if (accts.empty()) {
    store.setAccounts({}, store.lastUpdate());
    store.setProblem("");
    return true;
  }
  String token = settings.apiKey();
  if (!token.length()) store.setProblem("no API token");

  JsonDocument filter;
  filter["display_name"] = true;
  filter["followers"]    = true;
  filter["delta_24h"]    = true;
  filter["history"]      = true;

  // The list row's delta covers the user's "List window" (1w/1mo/...): the
  // server returns `history` spanning that window, and the delta is first->last.
  String range = settings.listRange();

  const std::vector<Account> before = store.snapshot();
  std::vector<Account> out;
  out.reserve(accts.size());
  std::vector<String> iconsTried;
  bool anyOk = false;
  bool giveUp = !token.length();   // server gone or token refused: stop asking
  for (const auto& ref : accts) {
    Account a;
    a.platform = ref.platform;
    a.handle   = ref.handle;
    // Start from the last good count, so a failed request does not blank it.
    for (const auto& old : before) {
      if (old.platform == ref.platform && old.handle == ref.handle) { a = old; break; }
    }
    if (giveUp) { out.push_back(a); continue; }

    String url = String(cfg::API_BASE) + "/social/" + ref.platform + "/" + ref.handle +
                 "?range=" + range;
    JsonDocument doc;
    int code = fetchAndParse(url, token, filter, doc);
    if (code == 200) {
      anyOk = true;
      a.note = "";
      a.sparkline.clear();
      a.displayName = (const char*)(doc["display_name"] | ref.handle.c_str());
      a.followers   = doc["followers"] | (long long)-1;
      JsonArrayConst hist = doc["history"].as<JsonArrayConst>();
      long long first = -1, last = -1;
      if (!hist.isNull()) {
        a.sparkline.reserve(hist.size());
        for (JsonVariantConst v : hist) {
          long long f = v | (long long)-1;
          if (f >= 0) {
            if (first < 0) first = f;
            last = f;
            a.sparkline.push_back((float)f);
          }
        }
      }
      // List delta over the window the server returned: first -> last point.
      // Falls back to delta_24h when history is unavailable.
      if (a.sparkline.size() >= 2 && first >= 0) {
        a.delta = last - first;
      } else {
        a.delta = doc["delta_24h"] | (long long)0;
      }
      a.fresh = a.followers >= 0;
    } else if (code == 404 || code == 400) {
      // The server answered: this one account is the problem, not the service.
      PlatformMeta meta;
      bool known = platforms.empty() || platforms.find(ref.platform, meta);
      a.fresh = false;
      a.note  = known ? "not found" : "not available";
      anyOk   = anyOk || !platforms.empty();
    } else {
      store.setProblem(problemText(code));
      giveUp = code < 0 || code == 401 || code == 403;
    }
    out.push_back(a);
    if (!giveUp && std::find(iconsTried.begin(), iconsTried.end(), ref.platform) == iconsTried.end()) {
      iconsTried.push_back(ref.platform);
      fetchIcon(ref.platform, token);
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }

  if (anyOk && !giveUp) store.setProblem("");
  store.setAccounts(std::move(out), anyOk ? time(nullptr) : store.lastUpdate());
  return anyOk;
}

bool fetchHistory(SettingsStore& settings, AccountStore& store,
                  const String& platform, const String& handle,
                  const String& range, uint32_t gen) {
  if (!platform.length() || !handle.length()) return false;
  String token = settings.apiKey();
  if (!token.length()) {
    store.setHistoryError(true);
    return false;
  }

  JsonDocument filter;
  filter["interval"]               = true;
  filter["points"][0]["ts"]        = true;
  filter["points"][0]["followers"] = true;

  String url = String(cfg::API_BASE) + "/history/" + platform + "/" + handle +
               "?range=" + range;
  JsonDocument doc;
  if (fetchAndParse(url, token, filter, doc) != 200) {
    if (store.historyGenCurrent(gen)) store.setHistoryError(true);
    return false;
  }
  if (!store.historyGenCurrent(gen)) return false;

  String interval = (const char*)(doc["interval"] | "");
  JsonArrayConst pts = doc["points"].as<JsonArrayConst>();
  if (pts.isNull() || pts.size() == 0) {
    store.setHistoryError(true);
    return false;
  }

  std::vector<float>  vals;
  std::vector<time_t> ts;
  vals.reserve(pts.size());
  ts.reserve(pts.size());
  for (JsonVariantConst p : pts) {
    long long f = p["followers"] | (long long)-1;
    if (f < 0) continue;
    vals.push_back((float)f);
    ts.push_back((time_t)(p["ts"] | (long long)0));
  }
  if (vals.empty()) { store.setHistoryError(true); return false; }

  // Downsample (preserving first + last) when the server returns more points
  // than the chart holds, so the displayed window and delta stay correct.
  if (vals.size() > cfg::HISTORY_POINTS) {
    const size_t total = vals.size();
    const size_t kept  = cfg::HISTORY_POINTS;
    std::vector<float>  dv;
    std::vector<time_t> dt;
    dv.reserve(kept);
    dt.reserve(kept);
    for (size_t i = 0; i < kept; ++i) {
      size_t src = (i * (total - 1)) / (kept - 1);
      dv.push_back(vals[src]);
      dt.push_back(ts[src]);
    }
    vals = std::move(dv);
    ts   = std::move(dt);
  }

  History h;
  h.key        = platform + "|" + handle;
  h.range      = range;
  h.interval   = interval;
  h.gen        = gen;
  h.values     = std::move(vals);
  h.timestamps = std::move(ts);
  if (!store.historyGenCurrent(gen)) return false;
  store.setHistory(std::move(h));
  store.setHistoryError(false);
  return true;
}

}  // namespace fetcher
