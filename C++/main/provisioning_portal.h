#pragma once
#include <WiFi.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <Preferences.h>

struct PortalCredentials {
  char ssid[33];
  char password[65];
};

inline bool readPortalCredentials(PortalCredentials& value) {
  Preferences prefs;
  if (!prefs.begin("storybox", true)) return false;
  const size_t size = prefs.getBytesLength("wifi_config");
  const bool ok = size == sizeof(value) && prefs.getBytes("wifi_config", &value, sizeof(value)) == sizeof(value);
  prefs.end();
  value.ssid[32] = 0;
  value.password[64] = 0;
  return ok && value.ssid[0];
}

class ProvisioningPortal {
 public:
  bool open(const String& name, const String& password) {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    WiFi.mode(WIFI_AP_STA);
    const IPAddress gateway(192, 168, 4, 1);
    if (!WiFi.softAPConfig(gateway, gateway, IPAddress(255, 255, 255, 0)) ||
        !WiFi.softAP(name.c_str(), password.c_str())) {
      WiFi.softAPdisconnect(true);
      WiFi.mode(WIFI_STA);
      return false;
    }

    dns.start(53, "*", gateway);
    web.on("/", HTTP_GET, [this]() { redirect(false, false); });
    web.on("/zh", HTTP_GET, [this]() { show(false); });
    web.on("/en", HTTP_GET, [this]() { show(true); });
    web.on("/zh/connect", HTTP_POST, [this]() { connect(false); });
    web.on("/en/connect", HTTP_POST, [this]() { connect(true); });
    web.on("/zh/scan", HTTP_POST, [this]() { scan(); redirect(false, false); });
    web.on("/en/scan", HTTP_POST, [this]() { scan(); redirect(true, false); });
    web.on("/en/", HTTP_GET, [this]() { redirect(true, false); });
    web.on("/zh/", HTTP_GET, [this]() { redirect(false, false); });
    web.onNotFound([this]() { redirect(false, false); });
    web.begin();
    scan();

    const uint32_t started = millis();
    while ((millis() - started < 300000 || state == State::Connecting || state == State::Success) &&
           !(state == State::Success && millis() - successAt >= 7000)) {
      dns.processNextRequest();
      web.handleClient();
      if (state == State::Connecting) {
        if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid) {
          Preferences prefs;
          bool saved = false;
          if (prefs.begin("storybox", false)) {
            PortalCredentials value{};
            ssid.toCharArray(value.ssid, sizeof(value.ssid));
            secret.toCharArray(value.password, sizeof(value.password));
            saved = prefs.putBytes("wifi_config", &value, sizeof(value)) == sizeof(value);
            prefs.end();
          }
          secret = "";
          if (saved) {
            state = State::Success;
            successAt = millis();
          } else {
            WiFi.disconnect(false, false);
            state = State::SaveError;
          }
        } else if (millis() - attemptAt >= 20000) {
          WiFi.disconnect(false, false);
          secret = "";
          state = State::Failed;
        }
      }
      delay(8);
    }

    const bool ok = state == State::Success && WiFi.status() == WL_CONNECTED;
    web.stop();
    dns.stop();
    WiFi.scanDelete();
    WiFi.softAPdisconnect(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    return ok;
  }

 private:
  enum class State { Choose, Connecting, Failed, BadInput, BusyScanning, SaveError, Success };
  State state = State::Choose;
  WebServer web{80};
  DNSServer dns;
  String ssid, secret;
  uint32_t attemptAt = 0, successAt = 0;

  static const char* text(bool en, const char* zh, const char* english) {
    return en ? english : zh;
  }

  static String escape(const String& source) {
    String out;
    out.reserve(source.length() + 12);
    for (size_t i = 0; i < source.length(); ++i) {
      const char ch = source[i];
      switch (ch) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: if (static_cast<uint8_t>(ch) >= 32) out += ch; break;
      }
    }
    return out;
  }

  void redirect(bool en, bool posted) {
    web.sendHeader("Location", en ? "http://192.168.4.1/en" : "http://192.168.4.1/zh");
    web.sendHeader("Cache-Control", "no-store");
    web.send(posted ? 303 : 302);
  }

  void scan() {
    if (state == State::Connecting || state == State::Success || WiFi.scanComplete() == WIFI_SCAN_RUNNING) return;
    WiFi.scanDelete();
    WiFi.scanNetworks(true);
    if (state == State::BusyScanning) state = State::Choose;
  }

  void connect(bool en) {
    if (state == State::Connecting || state == State::Success) {
      redirect(en, true);
      return;
    }
    const String candidate = web.arg("ssid");
    const String passphrase = web.arg("password");
    if (candidate.isEmpty() || candidate.length() > 32 ||
        (!passphrase.isEmpty() && (passphrase.length() < 8 || passphrase.length() > 64))) {
      state = State::BadInput;
    } else if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
      state = State::BusyScanning;
    } else {
      ssid = candidate;
      secret = passphrase;
      WiFi.disconnect(false, false);
      WiFi.begin(ssid.c_str(), secret.isEmpty() ? nullptr : secret.c_str());
      attemptAt = millis();
      state = State::Connecting;
    }
    redirect(en, true);
  }

  void show(bool en) {
    const char* langPath = en ? "en" : "zh";
    const bool connecting = state == State::Connecting;
    const bool success = state == State::Success;
    const int16_t networks = WiFi.scanComplete();
    String page;
    page.reserve(6200);
    page += en ? "<!doctype html><html lang='en'>" : "<!doctype html><html lang='zh-CN'>";
    page += "<head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
    if (connecting) page += "<meta http-equiv='refresh' content='2'>";
    page += "<title>";
    page += text(en, "故事盒配网", "Story Box Wi-Fi setup");
    page += R"HTML(</title><style>
*{box-sizing:border-box}body{margin:0;background:#fff8fb;color:#30242b;font:16px/1.55 system-ui,-apple-system,"Microsoft YaHei",sans-serif;padding:24px 14px}.card{margin:auto;max-width:480px;background:white;border:1px solid #f0dae4;border-radius:24px;box-shadow:0 10px 30px #ad3d6915;padding:24px}.top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:14px}.brand{color:#923355;font-weight:800}.lang,button{border-radius:100px;padding:10px 15px}.lang{border:1px solid #e4a2be;color:#923355;text-decoration:none;font-size:14px}h1{font-size:26px;margin:0 0 8px;line-height:1.2}p{margin:0 0 16px;color:#574650}label{display:block;font-weight:650;margin-top:13px}input,select{border:1px solid #e5c7d3;border-radius:10px;background:#fff8fb;color:inherit;width:100%;min-height:45px;font:inherit;padding:8px 10px}button{font:inherit;color:white;background:#a43663;border:0;font-weight:700;cursor:pointer}.submit{width:100%;margin-top:18px}.scan{background:#f9e5ee;color:#923355;margin-top:12px}.hint{display:block;color:#574650;font-size:13px;margin-top:5px}.status{padding:12px;border-radius:12px;background:#fff0f5;color:#79354f}.good{background:#e7f1de;color:#345521}
</style></head><body><main class='card'><header class='top'><span class='brand'>)HTML";
    page += text(en, "故事盒", "Story Box");
    page += "</span><a class='lang' href='";
    page += en ? "/zh'>" : "/en'>";
    page += text(en, "切换到英文", "Switch to Chinese");
    page += "</a></header><h1>";
    page += text(en, "连接无线网络", "Connect to Wi-Fi");
    page += "</h1>";

    if (success) {
      page += "<p class='status good' role='status'>";
      page += text(en, "无线网络已连接。请回到盒子，查看屏幕上的服务器连接状态。", "Wi-Fi connected. Check the box screen for server status.");
      page += "</p>";
    } else if (connecting) {
      page += "<p class='status' role='status'>";
      page += text(en, "正在连接无线网络，请保持连接盒子热点并稍候。", "Connecting to Wi-Fi. Stay on the box hotspot and wait.");
      page += "</p>";
    } else {
      page += "<p>";
      page += text(en, "选择或手动输入家里或教室的 2.4 吉赫无线网络，再输入密码。", "Choose or type your home or classroom 2.4 GHz Wi-Fi network, then enter its password.");
      page += "</p>";
      if (state == State::Failed || state == State::BadInput || state == State::BusyScanning || state == State::SaveError) {
        page += "<p class='status' role='status'>";
        if (state == State::Failed) page += text(en, "连接失败。请核对网络名称、密码及 2.4 吉赫设置，再试一次。", "Connection failed. Check the network name, the password, and the 2.4 GHz setting, then try again.");
        if (state == State::BadInput) page += text(en, "请输入有效的网络名称。需要密码的网络请填写 8 至 64 个字符。", "Enter a valid network name. For a secured network, use a password of 8 to 64 characters.");
        if (state == State::BusyScanning) page += text(en, "正在搜索网络，请稍候再连接。", "Networks are being scanned. Please wait before connecting.");
        if (state == State::SaveError) page += text(en, "无法保存网络设置，请重试。", "The network settings could not be saved. Please try again.");
        page += "</p>";
      }
      page += "<form action='/"; page += langPath; page += "/connect' method='post'>";
      if (networks > 0) {
        page += "<label for='found'>";
        page += text(en, "附近的网络", "Nearby networks");
        page += "</label><select id='found' onchange=\"document.getElementById('ssid').value=this.value\"><option value=''>";
        page += text(en, "请选择网络", "Select a network");
        page += "</option>";
        for (int i = 0; i < networks && i < 24; ++i) {
          const String name = escape(WiFi.SSID(i));
          if (name.isEmpty()) continue;
          page += "<option value='"; page += name; page += "'>"; page += name; page += "</option>";
        }
        page += "</select>";
      }
      page += "<label for='ssid'>";
      page += text(en, "网络名称", "Network name");
      page += "</label><input id='ssid' name='ssid' type='text' maxlength='32' required autocomplete='off' autocapitalize='none' spellcheck='false' value='";
      page += escape(ssid);
      page += "'><label for='password'>";
      page += text(en, "网络密码", "Network password");
      page += "</label><input id='password' name='password' type='password' maxlength='64' autocomplete='off' aria-describedby='pwhelp'><small id='pwhelp' class='hint'>";
      page += text(en, "没有密码的网络可留空。", "Leave blank if the network has no password.");
      page += "</small><button class='submit' type='submit'>";
      page += text(en, "保存并连接", "Save and connect");
      page += "</button></form>";
      if (networks == WIFI_SCAN_RUNNING) {
        page += "<p style='margin-top:16px'><a class='lang' href='/"; page += langPath; page += "'>";
        page += text(en, "刷新网络列表", "Refresh network list");
        page += "</a></p>";
      } else {
        page += "<form action='/"; page += langPath; page += "/scan' method='post'><button class='scan' type='submit'>";
        page += text(en, "搜索附近网络", "Scan for nearby networks");
        page += "</button></form>";
      }
    }
    page += "</main></body></html>";
    web.sendHeader("Cache-Control", "no-store");
    web.send(200, "text/html; charset=utf-8", page);
  }
};
