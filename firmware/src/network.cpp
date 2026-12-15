#include "network.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <cJSON.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <atomic>
#include <cstring>

namespace {
constexpr size_t capacity = 12;
constexpr uint32_t dhcpTimeout = 30000;
constexpr uint32_t wifiCheckInterval = 120000;
const IPAddress portalAddress(192, 168, 77, 2);
const IPAddress computerAddress(192, 168, 77, 1);
WebServer portal(portalAddress, 80);

struct Network {
    char ssid[33];
    char password[65];
};

struct Settings {
    Network networks[capacity];
    char mqtt[65];
    char managementPassword[64];
};

struct LegacySettings {
    Network network;
    char mqtt[65];
};

Settings settings = {};
Network candidate = {};
Network previous = {};
char targetSsid[33] = {};
enum class State { Idle, TryingSaved, Connected, TryingCandidate, Restoring };
State state = State::Idle;
size_t nextNetwork = 0;
uint32_t lastWifiCheck = 0;
uint32_t dhcpDeadline = 0;
std::atomic<bool> attemptFailed{false};
bool portalActive = false;
bool scanRequested = false;
esp_err_t scanError = ESP_OK;
uint32_t scanStarted = 0;
constexpr int32_t scanTimeout = 10000;
char token[33] = {};
const char* notice = "";

bool save(const Settings& updated) {
    Preferences preferences;
    return preferences.begin("wt32-wake", false) &&
        preferences.putBytes("network-v3", &updated, sizeof(updated)) == sizeof(updated);
}

void load() {
    Preferences preferences;
    if (!preferences.begin("wt32-wake", true) ||
        preferences.getBytes("network-v3", &settings, sizeof(settings)) == sizeof(settings)) {
        return;
    }
    if (preferences.getBytes("network-v2", &settings, sizeof(settings)) == sizeof(settings)) {
        memset(settings.managementPassword, 0, sizeof(settings.managementPassword));
        return;
    }
    LegacySettings old = {};
    if (preferences.getBytes("network-v1", &old, sizeof(old)) == sizeof(old)) {
        settings.networks[0] = old.network;
        memcpy(settings.mqtt, old.mqtt, sizeof(settings.mqtt));
    }
}

bool upsert(Settings& updated, const Network& network) {
    for (auto& entry : updated.networks) {
        if (entry.ssid[0] == '\0' || strcmp(entry.ssid, network.ssid) == 0) {
            entry = network;
            return true;
        }
    }
    return false;
}

bool readField(const cJSON* object, const char* key, char* output, size_t size) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(field) || strlen(field->valuestring) >= size) {
        return false;
    }
    strcpy(output, field->valuestring);
    return true;
}

bool validNetwork(const Network& network) {
    const size_t length = strlen(network.password);
    if (network.ssid[0] == '\0') {
        return false;
    }
    if (length == 64) {
        return strspn(network.password, "0123456789abcdefABCDEF") == length;
    }
    return length == 0 || length >= 8;
}

bool validManagementPassword(const char* password) {
    if (strlen(password) < 8) {
        return false;
    }
    for (; *password; ++password) {
        if (*password < 32 || *password > 126) {
            return false;
        }
    }
    return true;
}

bool authorize() {
    auto client = portal.client();
    if (client.localIP() != portalAddress || client.remoteIP() != computerAddress) {
        portal.send(403);
        return false;
    }
    if (!settings.managementPassword[0]) {
        portal.send(503, "text/plain; charset=utf-8", "请先通过 USB 初始化管理密码。");
        return false;
    }
    if (portal.authenticate("admin", settings.managementPassword)) {
        return true;
    }
    portal.requestAuthentication(BASIC_AUTH, "Wake card");
    return false;
}

bool connecting() {
    return state == State::TryingSaved || state == State::TryingCandidate ||
        state == State::Restoring;
}

String html(const String& value) {
    String escaped = value;
    escaped.replace("&", "&amp;");
    escaped.replace("<", "&lt;");
    escaped.replace(">", "&gt;");
    escaped.replace("\"", "&quot;");
    escaped.replace("'", "&#39;");
    return escaped;
}

void showPortal() {
    if (!authorize()) {
        return;
    }
    const int scanCount = scanError == ESP_OK ? WiFi.scanComplete() : 0;
    String page = F("<!doctype html><html lang=zh-CN><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>开机卡 Wi-Fi 配置</title>"
        "<style>"
        "*{box-sizing:border-box}body{margin:0;background:#f2f5fa;color:#1b293d;"
        "font:16px/1.55 system-ui,sans-serif}main{max-width:940px;margin:auto;"
        "padding:clamp(16px,4vw,36px)}h1,h2,p{margin:0}h1{font-size:clamp(25px,4vw,36px);"
        "line-height:1.2}h2{font-size:18px}.summary,.card{border-radius:16px;"
        "padding:clamp(16px,3vw,24px)}.summary{background:#182d4b;color:#fff;display:flex;"
        "align-items:center;justify-content:space-between;gap:16px;flex-wrap:wrap}"
        ".status{display:grid;min-width:0;gap:3px;overflow-wrap:anywhere}"
        ".status span{font-size:13px;color:#c6d6ec}.grid{display:grid;gap:16px;margin-top:16px;"
        "grid-template-columns:minmax(0,1fr) minmax(0,1.2fr);align-items:start}"
        ".card{background:#fff;border:1px solid #dce4ef;box-shadow:0 4px 18px #182d4b0a}"
        ".heading,.network,.actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}"
        ".heading,.network{justify-content:space-between}.network{border-top:1px solid #e6ecf4;"
        "padding-top:12px;margin-top:12px}.network strong{min-width:0;overflow-wrap:anywhere}"
        "label{display:grid;gap:5px;margin-top:14px;font-size:14px;font-weight:600}"
        "input,select,button{font:inherit;border:1px solid #b5c4d8;border-radius:8px;"
        "background:#fff;color:inherit;padding:8px 12px;min-height:42px}"
        "input,select{width:100%;min-width:0}button{color:#1e4a82;background:#f1f6fc;"
        "border-color:#d3e0f1;font-size:14px;font-weight:600;cursor:pointer}"
        "button:hover{background:#e3edf9}button:focus-visible,select:focus-visible,"
        "input:focus-visible{outline:2px solid #245cb1;outline-offset:2px}"
        ".primary{width:100%;margin-top:16px;color:#fff;background:#245cb1;border-color:#245cb1}"
        ".primary:hover{background:#1b4a94}.danger{color:#9c2c39;background:#fff;border-color:#ecd4d8}"
        ".danger:hover{background:#fdf0f2}.note,.muted{color:#485a72;font-size:14px;margin-top:12px}"
        ".notice{padding:10px 14px;border-radius:10px;background:#e6eef9;margin-top:12px}"
        "@media(max-width:680px){.grid{grid-template-columns:minmax(0,1fr)}}"
        "</style>");
    const bool isConnecting = connecting();
    if (isConnecting || scanStarted) {
        page += F("<meta http-equiv=refresh content=2>");
    }
    page += F("</head><body><main><header class=summary><h1>开机卡 Wi-Fi 配置</h1>"
        "<p class=status><span>当前网络</span><strong>");
    if (isConnecting) {
        page += F("正在连接 Wi-Fi…");
    } else {
        page += state == State::Connected ? html(WiFi.SSID()) : String("未连接");
    }
    page += F("</strong></p></header>");
    if (notice[0]) {
        page += F("<p class=notice role=status>");
        page += notice;
        page += F("</p>");
    }
    if (!isConnecting) {
        page += F("<div class=grid><section class=card><h2>已保存的 Wi-Fi</h2>");
        if (!settings.networks[0].ssid[0]) {
            page += F("<p class=muted>暂无已保存网络。</p>");
        }
        for (size_t i = 0; i < capacity && settings.networks[i].ssid[0]; ++i) {
            page += F("<form class=network method=post action=/switch><strong>");
            page += html(settings.networks[i].ssid);
            page += F("</strong><input type=hidden name=ssid value=\"");
            page += html(settings.networks[i].ssid);
            page += F("\"><input type=hidden name=token value=");
            page += token;
            page += F("><div class=actions><button>切换</button><button class=danger formaction=/forget "
                "onclick=\"return confirm('删除这个 Wi-Fi？')\">删除</button></div></form>");
        }
        page += F("</section><section class=card><div class=heading><h2>添加 Wi-Fi</h2>");
        if (scanStarted) {
            page += F("</div><p class=note role=status>正在扫描附近网络…</p>");
        } else {
            page += F("<form method=post action=/scan><input type=hidden name=token value=");
            page += token;
            page += F("><button>扫描附近网络</button></form></div>");
            if (scanError != ESP_OK) {
                page += F("<p class=notice role=status>扫描失败（");
                page += esp_err_to_name(scanError);
                page += F("）。请重试，也可以手动输入 Wi-Fi 名称。</p>");
            }
            page += F("<form method=post action=/connect>"
                "<label>附近 Wi-Fi<select aria-label='附近 Wi-Fi' "
                "onchange=\"document.getElementById('ssid').value=this.value\">"
                "<option value=''>选择网络或手动输入</option>");
            bool hasVisibleNetwork = false;
            for (int i = 0; i < scanCount && i < 64; ++i) {
                const String ssid = WiFi.SSID(i);
                if (!ssid.length()) {
                    continue;
                }
                hasVisibleNetwork = true;
                const String escaped = html(ssid);
                page += "<option value=\"";
                page += escaped;
                page += "\">";
                page += escaped;
                page += " (";
                page += WiFi.RSSI(i);
                page += " dBm)</option>";
            }
            page += F("</select></label>");
            if (scanRequested && scanError == ESP_OK && !hasVisibleNetwork) {
                page += F("<p class=note role=status>未发现可显示的 2.4 GHz Wi-Fi。</p>");
            }
            page += F("<label>Wi-Fi 名称"
                "<input id=ssid name=ssid required maxlength=32></label>"
                "<label>Wi-Fi 密码<input name=password type=password maxlength=64 "
                "placeholder='开放网络可留空'></label><input type=hidden name=token value=");
            page += token;
            page += F("><button class=primary>连接并保存</button></form>");
        }
        page += F("</section></div>");
    }
    page += F("</main></body></html>");
    portal.sendHeader("Cache-Control", "no-store");
    portal.send(200, "text/html; charset=utf-8", page);
}

void connect(const Network& network, State nextState) {
    esp_wifi_disconnect();
    attemptFailed = false;
    dhcpDeadline = 0;
    state = nextState;
    strcpy(targetSsid, network.ssid);
    wifi_config_t config = {};
    memcpy(config.sta.ssid, network.ssid, strlen(network.ssid));
    memcpy(config.sta.password, network.password, strlen(network.password));
    config.sta.threshold.authmode = network.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    if (esp_wifi_set_config(WIFI_IF_STA, &config) != ESP_OK ||
        esp_wifi_connect() != ESP_OK) {
        attemptFailed = true;
    }
}

bool canEdit() {
    if (!authorize()) {
        return false;
    }
    if (portal.arg("token") != token) {
        portal.send(403);
        return false;
    }
    if (connecting() || scanStarted) {
        portal.send(409, "text/plain; charset=utf-8", "请等待扫描或连接结束，再刷新页面。");
        return false;
    }
    return true;
}

size_t findNetwork(const String& ssid) {
    for (size_t i = 0; i < capacity && settings.networks[i].ssid[0]; ++i) {
        if (ssid == settings.networks[i].ssid) {
            return i;
        }
    }
    return capacity;
}

void redirectToPage() {
    portal.sendHeader("Location", "/");
    portal.send(303);
}

void tryNext();

void forgetNetwork() {
    if (!canEdit()) {
        return;
    }
    const size_t index = findNetwork(portal.arg("ssid"));
    if (index == capacity) {
        portal.send(404);
        return;
    }
    const bool removingCurrent = state == State::Connected &&
        WiFi.SSID() == settings.networks[index].ssid;
    Settings updated = settings;
    for (size_t i = index; i + 1 < capacity; ++i) {
        updated.networks[i] = updated.networks[i + 1];
    }
    updated.networks[capacity - 1] = {};
    if (!save(updated)) {
        portal.send(500, "text/plain; charset=utf-8", "未能保存，请重试。");
        return;
    }
    settings = updated;
    notice = "已删除 Wi-Fi。";
    redirectToPage();
    if (removingCurrent) {
        nextNetwork = 0;
        tryNext();
    }
}

void tryCandidate(const Network& requested) {
    previous = {};
    if (state == State::Connected) {
        const size_t index = findNetwork(WiFi.SSID());
        if (index < capacity) {
            previous = settings.networks[index];
        }
    }
    candidate = requested;
    notice = "";
    redirectToPage();
    if (strcmp(previous.ssid, candidate.ssid) == 0 &&
        strcmp(previous.password, candidate.password) == 0) {
        strcpy(targetSsid, candidate.ssid);
        attemptFailed = false;
        dhcpDeadline = 0;
        state = State::TryingCandidate;
    } else {
        connect(candidate, State::TryingCandidate);
    }
}

void switchNetwork() {
    if (!canEdit()) {
        return;
    }
    const size_t index = findNetwork(portal.arg("ssid"));
    if (index == capacity) {
        portal.send(404);
        return;
    }
    tryCandidate(settings.networks[index]);
}

void submitNetwork() {
    if (!canEdit()) {
        return;
    }
    const String ssid = portal.arg("ssid");
    const String password = portal.arg("password");
    Network requested = {};
    Settings updated = settings;
    if (!portal.hasArg("password") ||
        ssid.length() >= sizeof(requested.ssid) || password.length() >= sizeof(requested.password) ||
        strlen(ssid.c_str()) != ssid.length() || strlen(password.c_str()) != password.length()) {
        portal.send(400, "text/plain; charset=utf-8", "配网表单无效，请刷新页面。");
        return;
    }
    strcpy(requested.ssid, ssid.c_str());
    strcpy(requested.password, password.c_str());
    if (!validNetwork(requested) || !upsert(updated, requested)) {
        portal.send(400, "text/plain; charset=utf-8", "Wi-Fi 名称或密码无效，或已保存 12 个网络。");
        return;
    }
    tryCandidate(requested);
}

void tryNext() {
    if (nextNetwork < capacity && settings.networks[nextNetwork].ssid[0]) {
        connect(settings.networks[nextNetwork++], State::TryingSaved);
    } else {
        WiFi.disconnect();
        state = State::Idle;
    }
}

void connected() {
    state = State::Connected;
    Serial.println("Wi-Fi connected");
}

void restorePrevious() {
    if (previous.ssid[0]) {
        connect(previous, State::Restoring);
    } else {
        WiFi.disconnect();
        state = State::Idle;
    }
    previous = {};
}
}

void beginNetwork() {
    load();
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
        if (info.wifi_sta_disconnected.reason != WIFI_REASON_ASSOC_LEAVE) {
            attemptFailed = true;
        }
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    if (!settings.mqtt[0]) {
        Serial.println("Waiting for serial configuration");
    }
    lastWifiCheck = millis();
    tryNext();
}

void beginWiredManagement() {
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    for (size_t i = 0; i < sizeof(random); ++i) {
        snprintf(token + 2 * i, 3, "%02x", random[i]);
    }
    portal.on("/", HTTP_GET, showPortal);
    portal.on("/scan", HTTP_POST, [] {
        if (canEdit()) {
            scanRequested = true;
            // Arduino's scan-done handler owns the driver's result list.
            WiFi.scanDelete();
            wifi_scan_config_t config = {};
            config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
            config.scan_time.active.min = 100;
            config.scan_time.active.max = 300;
            config.home_chan_dwell_time = 30;
            scanError = esp_wifi_scan_start(&config, false);
            if (scanError == ESP_OK) {
                scanStarted = millis() | 1U;
            }
            redirectToPage();
        }
    });
    portal.on("/connect", HTTP_POST, submitNetwork);
    portal.on("/forget", HTTP_POST, forgetNetwork);
    portal.on("/switch", HTTP_POST, switchNetwork);
    portal.begin();
    portalActive = true;
}

void serviceNetwork() {
    if (scanStarted) {
        if (WiFi.scanComplete() >= 0) {
            scanStarted = 0;
        } else if (static_cast<int32_t>(millis() - scanStarted) >= scanTimeout) {
            esp_wifi_scan_stop();
            scanError = ESP_ERR_TIMEOUT;
            scanStarted = 0;
        }
    }
    if (portalActive) {
        portal.handleClient();
    }
    if (scanStarted) {
        return;
    }
    const bool online = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
    if (state == State::Connected && !online) {
        nextNetwork = 0;
        tryNext();
        return;
    }
    const uint32_t now = millis();
    if (now - lastWifiCheck >= wifiCheckInterval) {
        lastWifiCheck = now;
        if (!online && !connecting() && settings.networks[0].ssid[0]) {
            Serial.println("Retrying saved Wi-Fi networks");
            nextNetwork = 0;
            tryNext();
            return;
        }
    }
    if (!connecting()) {
        return;
    }
    wifi_ap_record_t accessPoint = {};
    const bool associated = esp_wifi_sta_get_ap_info(&accessPoint) == ESP_OK &&
        strcmp(reinterpret_cast<const char*>(accessPoint.ssid), targetSsid) == 0;
    const bool ready = online && associated;
    if (associated && !ready && !dhcpDeadline) {
        dhcpDeadline = millis() + dhcpTimeout;
    }
    const bool failed = attemptFailed ||
        (associated && !ready && static_cast<int32_t>(millis() - dhcpDeadline) >= 0);
    if (state == State::TryingCandidate && ready && !failed) {
        Settings updated = settings;
        upsert(updated, candidate);
        for (size_t i = 0; i < capacity; ++i) {
            if (strcmp(updated.networks[i].ssid, candidate.ssid) == 0) {
                for (size_t j = i; j > 0; --j) {
                    updated.networks[j] = updated.networks[j - 1];
                }
                updated.networks[0] = candidate;
                break;
            }
        }
        if (save(updated)) {
            settings = updated;
            previous = {};
            notice = "已连接，已设为首选网络。";
            connected();
        } else {
            notice = "已连接，但保存失败。请重试。";
            restorePrevious();
        }
        candidate = {};
    } else if (state == State::TryingCandidate && failed) {
        candidate = {};
        notice = "连接失败，请检查网络和密码后重试。";
        restorePrevious();
    } else if (ready && !failed) {
        if (state == State::Restoring) {
            notice = "切换未完成，已恢复原网络。";
        }
        connected();
    } else if (failed) {
        if (state == State::Restoring) {
            nextNetwork = 0;
            notice = "原网络恢复失败，正在尝试已保存的网络。";
        }
        tryNext();
    }
}

const char* mqttPassword() {
    return settings.mqtt;
}

void saveNetworkSettings(const char* line) {
    auto* object = cJSON_ParseWithOpts(line, nullptr, true);
    Settings updated = settings;
    Network requested = {};
    const bool hasNetwork = cJSON_HasObjectItem(object, "ssid");
    const bool hasManagement = cJSON_HasObjectItem(object, "management_password");
    const bool hasMqtt = cJSON_HasObjectItem(object, "mqtt_password");
    const bool valid = cJSON_IsObject(object) && (hasNetwork || hasManagement || hasMqtt) &&
        (!hasNetwork || (readField(object, "ssid", requested.ssid, sizeof(requested.ssid)) &&
            readField(object, "wifi_password", requested.password, sizeof(requested.password)) &&
            validNetwork(requested) && upsert(updated, requested))) &&
        (!hasManagement || (readField(object, "management_password", updated.managementPassword,
            sizeof(updated.managementPassword)) &&
            validManagementPassword(updated.managementPassword))) &&
        (!hasMqtt || (readField(object, "mqtt_password", updated.mqtt, sizeof(updated.mqtt)) &&
            updated.mqtt[0]));
    cJSON_Delete(object);
    if (!valid) {
        Serial.println("Invalid settings");
        return;
    }
    if (!save(updated)) {
        Serial.println("Could not save settings");
        return;
    }
    Serial.println("Settings saved");
    Serial.flush();
    ESP.restart();
}
