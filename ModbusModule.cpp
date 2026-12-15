#include <SPI.h>
#include <ETH.h>
#include <WebServer.h>
#include <Preferences.h>

#define PIN_W5500_SCK   4
#define PIN_W5500_MISO  5
#define PIN_W5500_MOSI  6
#define PIN_W5500_CS    7
#define PIN_W5500_INT  -1
#define PIN_W5500_RST  -1

#define PIN_OUT1        0
#define PIN_OUT2        1
#define PIN_IN1         2
#define PIN_IN2         3

#define PIN_LED_STATE   8

#define RELAY_ON        HIGH
#define RELAY_OFF       LOW
#define INPUT_ACTIVE    LOW

#define FW_VERSION      "3.0.1"
#define DEVICE_MODEL    "ModbusModule"

struct Config {
  bool useDhcp;
  uint8_t ip[4];
  uint8_t mask[4];
  uint8_t gw[4];
  uint8_t mac[6];
  uint16_t modbusPort;
  uint8_t unitId;
  uint16_t watchdogSec;
  bool telnetEnable;
  uint16_t telnetPort;
  char telnetPass[32];
  uint32_t uartBaud;
};

Config cfg;
Preferences prefs;

NetworkServer* mbServer = nullptr;
NetworkClient mbClient;

NetworkServer* telnetServer = nullptr;
NetworkClient telnetClient;

WebServer webServer(80);

bool outState[2] = {false, false};
bool inState[2]  = {false, false};
unsigned long lastModbusPacketMs = 0;
uint32_t mbPacketCounter = 0;
bool ethConnected = false;

bool telnetAuthed = false;
String serialBuf = "";
String telnetBuf = "";

void setDefaultConfig() {
  cfg.useDhcp = false;
  cfg.ip[0] = 192; cfg.ip[1] = 168; cfg.ip[2] = 1; cfg.ip[3] = 100;
  cfg.mask[0] = 255; cfg.mask[1] = 255; cfg.mask[2] = 255; cfg.mask[3] = 0;
  cfg.gw[0] = 192; cfg.gw[1] = 168; cfg.gw[2] = 1; cfg.gw[3] = 1;
  cfg.mac[0] = 0xDE; cfg.mac[1] = 0xAD; cfg.mac[2] = 0xBE;
  cfg.mac[3] = 0xEF; cfg.mac[4] = 0xFE; cfg.mac[5] = 0x01;
  cfg.modbusPort = 502;
  cfg.unitId = 1;
  cfg.watchdogSec = 0;
  cfg.telnetEnable = true;
  cfg.telnetPort = 23;
  strcpy(cfg.telnetPass, "");
  cfg.uartBaud = 115200;
}

void loadConfig() {
  prefs.begin("mm_v3", true);
  if (!prefs.getBool("init", false)) {
    prefs.end();
    setDefaultConfig();
    return;
  }
  cfg.useDhcp      = prefs.getBool("dhcp", false);
  prefs.getBytes("ip", cfg.ip, 4);
  prefs.getBytes("mask", cfg.mask, 4);
  prefs.getBytes("gw", cfg.gw, 4);
  prefs.getBytes("mac", cfg.mac, 6);
  cfg.modbusPort   = prefs.getUShort("mb_port", 502);
  cfg.unitId       = prefs.getUChar("mb_uid", 1);
  cfg.watchdogSec  = prefs.getUShort("mb_wd", 0);
  cfg.telnetEnable = prefs.getBool("tel_en", true);
  cfg.telnetPort   = prefs.getUShort("tel_port", 23);
  prefs.getString("tel_pass", cfg.telnetPass, sizeof(cfg.telnetPass));
  cfg.uartBaud     = prefs.getUInt("uart_bd", 115200);
  prefs.end();
}

void saveConfig() {
  prefs.begin("mm_v3", false);
  prefs.putBool("init", true);
  prefs.putBool("dhcp", cfg.useDhcp);
  prefs.putBytes("ip", cfg.ip, 4);
  prefs.putBytes("mask", cfg.mask, 4);
  prefs.putBytes("gw", cfg.gw, 4);
  prefs.putBytes("mac", cfg.mac, 6);
  prefs.putUShort("mb_port", cfg.modbusPort);
  prefs.putUChar("mb_uid", cfg.unitId);
  prefs.putUShort("mb_wd", cfg.watchdogSec);
  prefs.putBool("tel_en", cfg.telnetEnable);
  prefs.putUShort("tel_port", cfg.telnetPort);
  prefs.putString("tel_pass", cfg.telnetPass);
  prefs.putUInt("uart_bd", cfg.uartBaud);
  prefs.end();
}

void applyOutputs() {
  digitalWrite(PIN_OUT1, outState[0] ? RELAY_ON : RELAY_OFF);
  digitalWrite(PIN_OUT2, outState[1] ? RELAY_ON : RELAY_OFF);
}

void readInputs() {
  inState[0] = (digitalRead(PIN_IN1) == INPUT_ACTIVE);
  inState[1] = (digitalRead(PIN_IN2) == INPUT_ACTIVE);
}

bool parseIP(const String& s, uint8_t out[4]) {
  int parts[4];
  if (sscanf(s.c_str(), "%d.%d.%d.%d", &parts[0], &parts[1], &parts[2], &parts[3]) != 4) return false;
  for (int i = 0; i < 4; i++) {
    if (parts[i] < 0 || parts[i] > 255) return false;
    out[i] = (uint8_t)parts[i];
  }
  return true;
}

bool parseMAC(const String& s, uint8_t out[6]) {
  int parts[6];
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &parts[0], &parts[1], &parts[2], &parts[3], &parts[4], &parts[5]) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (parts[i] < 0 || parts[i] > 255) return false;
    out[i] = (uint8_t)parts[i];
  }
  return true;
}

String ipToStr(const uint8_t ip[4]) {
  return String(ip[0]) + "." + String(ip[1]) + "." + String(ip[2]) + "." + String(ip[3]);
}

String macToStr(const uint8_t mac[6]) {
  char buf[20];
  sprintf(buf, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

void onEthEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname("mm-controller");
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      ethConnected = true;
      Serial.println("\r\n[ETH] Link UP");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      ethConnected = true;
      Serial.print("[ETH] IP: ");
      Serial.println(ETH.localIP());
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
    case ARDUINO_EVENT_ETH_STOP:
      ethConnected = false;
      Serial.println("\r\n[ETH] Link DOWN");
      break;
    default:
      break;
  }
}

void printPrompt(Stream& io) {
  io.print("mm> ");
}

void handleCliCommand(String cmd, Stream& io, bool isTelnet) {
  cmd.trim();
  if (cmd.length() == 0) {
    printPrompt(io);
    return;
  }

  if (cmd == "help" || cmd == "?") {
    io.println("Commands:");
    io.println("  status                  - show network, IO & system status");
    io.println("  ip <ip> <mask> [gw]     - set static IP");
    io.println("  dhcp                    - enable DHCP");
    io.println("  mac <xx:xx:xx:xx:xx:xx> - set MAC address");
    io.println("  mbport <1-65535>        - set Modbus TCP port");
    io.println("  unitid <1-247>          - set Modbus Unit ID");
    io.println("  wd <0-3600>             - set Modbus watchdog (sec, 0=off)");
    io.println("  telnet <on|off>         - enable/disable Telnet");
    io.println("  telport <1-65535>       - set Telnet port");
    io.println("  telpass <pass|none>     - set or clear Telnet password");
    io.println("  baud <9600..115200>     - set UART baud rate");
    io.println("  out <1|2> <0|1>         - switch relay output manually");
    io.println("  save                    - save config to NVS");
    io.println("  defaults                - reset config to factory defaults");
    io.println("  reboot                  - reboot controller");
    if (isTelnet) io.println("  exit                    - close Telnet session");
  }
  else if (cmd == "status") {
    io.println("=== " + String(DEVICE_MODEL) + " (FW " + String(FW_VERSION) + ") ===");
    io.println("Link       : " + String(ethConnected ? "UP" : "DOWN"));
    io.println("IP         : " + ETH.localIP().toString() + (cfg.useDhcp ? " (DHCP)" : " (Static)"));
    io.println("Mask / GW  : " + ipToStr(cfg.mask) + " / " + ipToStr(cfg.gw));
    io.println("MAC        : " + ETH.macAddress());
    io.println("Modbus TCP : port=" + String(cfg.modbusPort) + ", unit=" + String(cfg.unitId) + ", wd=" + String(cfg.watchdogSec) + "s, pkts=" + String(mbPacketCounter));
    io.println("Telnet     : " + String(cfg.telnetEnable ? "on" : "off") + " (port " + String(cfg.telnetPort) + ")");
    io.println("UART Baud  : " + String(cfg.uartBaud));
    io.println("Inputs     : IN1=" + String(inState[0] ? "1" : "0") + " IN2=" + String(inState[1] ? "1" : "0"));
    io.println("Outputs    : OUT1=" + String(outState[0] ? "1" : "0") + " OUT2=" + String(outState[1] ? "1" : "0"));
    io.println("CPU / Up   : " + String(getCpuFrequencyMhz()) + " MHz / " + String(millis() / 1000) + " s");
  }
  else if (cmd == "dhcp") {
    cfg.useDhcp = true;
    io.println("OK: DHCP enabled (type 'save' and 'reboot').");
  }
  else if (cmd.startsWith("ip ")) {
    String args = cmd.substring(3);
    args.trim();
    int sp1 = args.indexOf(' ');
    if (sp1 > 0) {
      String sIp = args.substring(0, sp1);
      String rest = args.substring(sp1 + 1);
      rest.trim();
      int sp2 = rest.indexOf(' ');
      String sMask = (sp2 > 0) ? rest.substring(0, sp2) : rest;
      String sGw   = (sp2 > 0) ? rest.substring(sp2 + 1) : "";
      sGw.trim();

      uint8_t nIp[4], nMask[4], nGw[4];
      if (parseIP(sIp, nIp) && parseIP(sMask, nMask)) {
        memcpy(cfg.ip, nIp, 4);
        memcpy(cfg.mask, nMask, 4);
        if (sGw.length() > 0 && parseIP(sGw, nGw)) memcpy(cfg.gw, nGw, 4);
        cfg.useDhcp = false;
        io.println("OK: Static IP set (type 'save' and 'reboot').");
      } else {
        io.println("ERR: Invalid IP or mask.");
      }
    } else {
      io.println("Usage: ip <ip> <mask> [gateway]");
    }
  }
  else if (cmd.startsWith("mac ")) {
    uint8_t nMac[6];
    if (parseMAC(cmd.substring(4), nMac)) {
      memcpy(cfg.mac, nMac, 6);
      io.println("OK: MAC set (type 'save' and 'reboot').");
    } else {
      io.println("ERR: Invalid MAC format.");
    }
  }
  else if (cmd.startsWith("mbport ")) {
    int p = cmd.substring(7).toInt();
    if (p >= 1 && p <= 65535) {
      cfg.modbusPort = p;
      io.println("OK: Modbus port = " + String(p));
    } else io.println("ERR: Port 1..65535.");
  }
  else if (cmd.startsWith("unitid ")) {
    int u = cmd.substring(7).toInt();
    if (u >= 1 && u <= 247) {
      cfg.unitId = u;
      io.println("OK: Unit ID = " + String(u));
    } else io.println("ERR: Unit ID 1..247.");
  }
  else if (cmd.startsWith("wd ")) {
    int w = cmd.substring(3).toInt();
    if (w >= 0 && w <= 3600) {
      cfg.watchdogSec = w;
      io.println("OK: Watchdog = " + String(w) + " s");
    } else io.println("ERR: Range 0..3600.");
  }
  else if (cmd.startsWith("telnet ")) {
    String v = cmd.substring(7);
    v.trim();
    if (v == "on" || v == "1") { cfg.telnetEnable = true; io.println("OK: Telnet enabled."); }
    else if (v == "off" || v == "0") { cfg.telnetEnable = false; io.println("OK: Telnet disabled."); }
    else io.println("Usage: telnet <on|off>");
  }
  else if (cmd.startsWith("telport ")) {
    int p = cmd.substring(8).toInt();
    if (p >= 1 && p <= 65535) {
      cfg.telnetPort = p;
      io.println("OK: Telnet port = " + String(p));
    } else io.println("ERR: Port 1..65535.");
  }
  else if (cmd.startsWith("telpass ")) {
    String pw = cmd.substring(8);
    pw.trim();
    if (pw == "none") {
      strcpy(cfg.telnetPass, "");
      io.println("OK: Telnet password cleared.");
    } else {
      pw.toCharArray(cfg.telnetPass, sizeof(cfg.telnetPass));
      io.println("OK: Telnet password set.");
    }
  }
  else if (cmd.startsWith("baud ")) {
    uint32_t b = cmd.substring(5).toInt();
    if (b == 9600 || b == 19200 || b == 38400 || b == 57600 || b == 115200) {
      cfg.uartBaud = b;
      io.println("OK: UART baud = " + String(b));
    } else io.println("ERR: Supported 9600, 19200, 38400, 57600, 115200.");
  }
  else if (cmd.startsWith("out ")) {
    int ch = 0, val = 0;
    if (sscanf(cmd.c_str() + 4, "%d %d", &ch, &val) == 2 && (ch == 1 || ch == 2) && (val == 0 || val == 1)) {
      outState[ch - 1] = (val == 1);
      applyOutputs();
      io.println("OK: OUT" + String(ch) + " = " + String(val));
    } else io.println("Usage: out <1|2> <0|1>");
  }
  else if (cmd == "save") {
    saveConfig();
    io.println("OK: Saved to NVS.");
  }
  else if (cmd == "defaults") {
    setDefaultConfig();
    saveConfig();
    io.println("OK: Defaults restored (rebooting...)");
    delay(200);
    ESP.restart();
  }
  else if (cmd == "reboot") {
    io.println("Rebooting...");
    delay(200);
    ESP.restart();
  }
  else if (cmd == "exit" && isTelnet) {
    io.println("Bye.");
    telnetClient.stop();
    return;
  }
  else {
    io.println("Unknown command. Type 'help'.");
  }

  printPrompt(io);
}

const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>modbusmodule</title>
</head>
<body>
<div class="wrap">
  <h2>ModbusModule &mdash; Control Panel</h2>

  <div class="card">
    <div class="row">
      <span>Discrete Input 1 (IN1)</span>
      <span id="in1" class="badge off">0 (OPEN)</span>
    </div>
    <div class="row">
      <span>Discrete Input 2 (IN2)</span>
      <span id="in2" class="badge off">0 (OPEN)</span>
    </div>
    <div class="row">
      <span>Relay Output 1 (OUT1)</span>
      <div>
        <span id="out1" class="badge off" style="margin-right:8px">OFF</span>
        <button onclick="toggleOut(1)">Toggle</button>
      </div>
    </div>
    <div class="row">
      <span>Relay Output 2 (OUT2)</span>
      <div>
        <span id="out2" class="badge off" style="margin-right:8px">OFF</span>
        <button onclick="toggleOut(2)">Toggle</button>
      </div>
    </div>
    <div class="meta" id="meta">Loading status...</div>
  </div>

  <div class="card">
    <h2 style="font-size:15px">Network &amp; Protocol Settings</h2>
    <form method="POST" action="/save">
      <div class="grid">
        <div><label>IP Address</label><input type="text" name="ip" id="f_ip"></div>
        <div><label>Subnet Mask</label><input type="text" name="mask" id="f_mask"></div>
        <div><label>Gateway</label><input type="text" name="gw" id="f_gw"></div>
        <div><label>Modbus TCP Port</label><input type="number" name="mbport" id="f_mbport"></div>
        <div><label>Modbus Unit ID (1-247)</label><input type="number" name="unitid" id="f_unitid"></div>
        <div><label>Watchdog (sec, 0=off)</label><input type="number" name="wd" id="f_wd"></div>
        <div><label>Telnet Port</label><input type="number" name="telport" id="f_telport"></div>
        <div><label>Telnet Password (empty=keep)</label><input type="password" name="telpass" placeholder="unchanged"></div>
      </div>
      <div style="margin-top:10px;font-size:13px">
        <label style="display:inline-flex;align-items:center;gap:6px;cursor:pointer">
          <input type="checkbox" name="dhcp" id="f_dhcp"> Use DHCP
        </label>
        <label style="display:inline-flex;align-items:center;gap:6px;margin-left:16px;cursor:pointer">
          <input type="checkbox" name="telen" id="f_telen"> Enable Telnet
        </label>
      </div>
      <div style="margin-top:12px;display:flex;gap:8px">
        <button type="submit">Save &amp; Reboot</button>
        <button type="button" class="red" onclick="if(confirm('Reboot device?'))fetch('/reboot',{method:'POST'})">Reboot</button>
      </div>
    </form>
  </div>
</div>

<script>
let loadedCfg = false;
function setBadge(id, active, textOn, textOff){
  const el = document.getElementById(id);
  el.className = 'badge ' + (active ? 'on' : 'off');
  el.textContent = active ? textOn : textOff;
}
async function poll(){
  try{
    const r = await fetch('/api/status');
    const d = await r.json();
    setBadge('in1', d.in1, '1 (CLOSED)', '0 (OPEN)');
    setBadge('in2', d.in2, '1 (CLOSED)', '0 (OPEN)');
    setBadge('out1', d.out1, 'ON (1)', 'OFF (0)');
    setBadge('out2', d.out2, 'ON (1)', 'OFF (0)');
    document.getElementById('meta').textContent =
      `FW ${d.fw} | Uptime: ${d.uptime}s | Modbus pkts: ${d.pkts} | MAC: ${d.mac}`;
    if(!loadedCfg){
      document.getElementById('f_ip').value = d.ip;
      document.getElementById('f_mask').value = d.mask;
      document.getElementById('f_gw').value = d.gw;
      document.getElementById('f_mbport').value = d.mbport;
      document.getElementById('f_unitid').value = d.unitid;
      document.getElementById('f_wd').value = d.wd;
      document.getElementById('f_telport').value = d.telport;
      document.getElementById('f_dhcp').checked = d.dhcp;
      document.getElementById('f_telen').checked = d.telen;
      loadedCfg = true;
    }
  }catch(e){}
}
async function toggleOut(ch){
  await fetch('/api/toggle?ch=' + ch, {method:'POST'});
  poll();
}
poll();
setInterval(poll, 1200);
</script>
</body>
</html>
)rawliteral";

void setupWebServer() {
  webServer.on("/", HTTP_GET, []() {
    webServer.send_P(200, "text/html", INDEX_HTML);
  });

  webServer.on("/api/status", HTTP_GET, []() {
    String json = "{";
    json += "\"fw\":\"" + String(FW_VERSION) + "\",";
    json += "\"in1\":" + String(inState[0] ? "true" : "false") + ",";
    json += "\"in2\":" + String(inState[1] ? "true" : "false") + ",";
    json += "\"out1\":" + String(outState[0] ? "true" : "false") + ",";
    json += "\"out2\":" + String(outState[1] ? "true" : "false") + ",";
    json += "\"uptime\":" + String(millis() / 1000) + ",";
    json += "\"pkts\":" + String(mbPacketCounter) + ",";
    json += "\"mac\":\"" + ETH.macAddress() + "\",";
    json += "\"ip\":\"" + ipToStr(cfg.ip) + "\",";
    json += "\"mask\":\"" + ipToStr(cfg.mask) + "\",";
    json += "\"gw\":\"" + ipToStr(cfg.gw) + "\",";
    json += "\"mbport\":" + String(cfg.modbusPort) + ",";
    json += "\"unitid\":" + String(cfg.unitId) + ",";
    json += "\"wd\":" + String(cfg.watchdogSec) + ",";
    json += "\"telport\":" + String(cfg.telnetPort) + ",";
    json += "\"dhcp\":" + String(cfg.useDhcp ? "true" : "false") + ",";
    json += "\"telen\":" + String(cfg.telnetEnable ? "true" : "false");
    json += "}";
    webServer.send(200, "application/json", json);
  });

  webServer.on("/api/toggle", HTTP_POST, []() {
    int ch = webServer.arg("ch").toInt();
    if (ch == 1 || ch == 2) {
      outState[ch - 1] = !outState[ch - 1];
      applyOutputs();
    }
    webServer.send(200, "text/plain", "OK");
  });

  webServer.on("/save", HTTP_POST, []() {
    uint8_t nIp[4], nMask[4], nGw[4];
    if (parseIP(webServer.arg("ip"), nIp)) memcpy(cfg.ip, nIp, 4);
    if (parseIP(webServer.arg("mask"), nMask)) memcpy(cfg.mask, nMask, 4);
    if (parseIP(webServer.arg("gw"), nGw)) memcpy(cfg.gw, nGw, 4);

    int mbp = webServer.arg("mbport").toInt();
    if (mbp >= 1 && mbp <= 65535) cfg.modbusPort = mbp;

    int uid = webServer.arg("unitid").toInt();
    if (uid >= 1 && uid <= 247) cfg.unitId = uid;

    int wd = webServer.arg("wd").toInt();
    if (wd >= 0 && wd <= 3600) cfg.watchdogSec = wd;

    int tp = webServer.arg("telport").toInt();
    if (tp >= 1 && tp <= 65535) cfg.telnetPort = tp;

    cfg.useDhcp = webServer.hasArg("dhcp");
    cfg.telnetEnable = webServer.hasArg("telen");

    String pw = webServer.arg("telpass");
    if (pw.length() > 0) {
      pw.toCharArray(cfg.telnetPass, sizeof(cfg.telnetPass));
    }

    saveConfig();
    webServer.send(200, "text/html", "<html><body style='background:#181a1f;color:#fff;font-family:sans-serif;padding:20px'>Saved. Rebooting...</body></html>");
    delay(400);
    ESP.restart();
  });

  webServer.on("/reboot", HTTP_POST, []() {
    webServer.send(200, "text/plain", "Rebooting");
    delay(300);
    ESP.restart();
  });

  webServer.begin();
}

void handleModbusTCP() {
  if (!mbServer) return;

  if (mbServer->hasClient()) {
    if (mbClient) mbClient.stop();
    mbClient = mbServer->accept();
  }

  if (!mbClient || !mbClient.connected()) return;

  int avail = mbClient.available();
  if (avail < 8) return;

  uint8_t req[260];
  int len = mbClient.read(req, min(avail, 260));
  if (len < 8) return;

  uint16_t protoId = (req[2] << 8) | req[3];
  uint8_t  unitId  = req[6];
  uint8_t  func    = req[7];

  if (protoId != 0) return;
  if (unitId != cfg.unitId && unitId != 0 && unitId != 255) return;

  lastModbusPacketMs = millis();
  mbPacketCounter++;

  uint8_t resp[64];
  resp[0] = req[0];
  resp[1] = req[1];
  resp[2] = 0x00;
  resp[3] = 0x00;
  resp[6] = unitId;

  uint8_t exCode = 0;

  if (func == 0x01 && len >= 12) {
    uint16_t startAddr = (req[8] << 8) | req[9];
    uint16_t qty       = (req[10] << 8) | req[11];
    if (qty >= 1 && qty <= 2 && (startAddr + qty) <= 2) {
      uint8_t bits = 0;
      for (uint16_t i = 0; i < qty; i++) {
        if (outState[startAddr + i]) bits |= (1 << i);
      }
      resp[4] = 0x00; resp[5] = 4;
      resp[7] = 0x01;
      resp[8] = 1;
      resp[9] = bits;
      mbClient.write(resp, 10);
      return;
    } else exCode = 0x02;
  }
  else if (func == 0x02 && len >= 12) {
    uint16_t startAddr = (req[8] << 8) | req[9];
    uint16_t qty       = (req[10] << 8) | req[11];
    if (qty >= 1 && qty <= 2 && (startAddr + qty) <= 2) {
      uint8_t bits = 0;
      for (uint16_t i = 0; i < qty; i++) {
        if (inState[startAddr + i]) bits |= (1 << i);
      }
      resp[4] = 0x00; resp[5] = 4;
      resp[7] = 0x02;
      resp[8] = 1;
      resp[9] = bits;
      mbClient.write(resp, 10);
      return;
    } else exCode = 0x02;
  }
  else if ((func == 0x03 || func == 0x04) && len >= 12) {
    uint16_t startAddr = (req[8] << 8) | req[9];
    uint16_t qty       = (req[10] << 8) | req[11];
    if (qty >= 1 && qty <= 4 && (startAddr + qty) <= 4) {
      uint16_t regs[4];
      regs[0] = (inState[0] ? 1 : 0) | (inState[1] ? 2 : 0);
      regs[1] = (outState[0] ? 1 : 0) | (outState[1] ? 2 : 0);
      regs[2] = (uint16_t)(millis() / 1000);
      regs[3] = 0x0301;

      uint8_t byteCnt = qty * 2;
      resp[4] = 0x00; resp[5] = 3 + byteCnt;
      resp[7] = func;
      resp[8] = byteCnt;
      for (uint16_t i = 0; i < qty; i++) {
        resp[9 + i * 2]     = (regs[startAddr + i] >> 8) & 0xFF;
        resp[9 + i * 2 + 1] = regs[startAddr + i] & 0xFF;
      }
      mbClient.write(resp, 9 + byteCnt);
      return;
    } else exCode = 0x02;
  }
  else if (func == 0x05 && len >= 12) {
    uint16_t addr = (req[8] << 8) | req[9];
    uint16_t val  = (req[10] << 8) | req[11];
    if (addr < 2 && (val == 0xFF00 || val == 0x0000)) {
      outState[addr] = (val == 0xFF00);
      applyOutputs();
      memcpy(resp, req, 12);
      mbClient.write(resp, 12);
      return;
    } else exCode = (addr >= 2) ? 0x02 : 0x03;
  }
  else if (func == 0x06 && len >= 12) {
    uint16_t addr = (req[8] << 8) | req[9];
    uint16_t val  = (req[10] << 8) | req[11];
    if (addr == 0x0001) {
      outState[0] = (val & 0x01) != 0;
      outState[1] = (val & 0x02) != 0;
      applyOutputs();
      memcpy(resp, req, 12);
      mbClient.write(resp, 12);
      return;
    } else exCode = 0x02;
  }
  else if (func == 0x0F && len >= 14) {
    uint16_t startAddr = (req[8] << 8) | req[9];
    uint16_t qty       = (req[10] << 8) | req[11];
    uint8_t  dataByte  = req[13];
    if (qty >= 1 && qty <= 2 && (startAddr + qty) <= 2) {
      for (uint16_t i = 0; i < qty; i++) {
        outState[startAddr + i] = ((dataByte >> i) & 0x01) != 0;
      }
      applyOutputs();
      resp[4] = 0x00; resp[5] = 6;
      resp[7] = 0x0F;
      resp[8] = req[8]; resp[9] = req[9];
      resp[10] = req[10]; resp[11] = req[11];
      mbClient.write(resp, 12);
      return;
    } else exCode = 0x02;
  }
  else {
    exCode = 0x01;
  }

  resp[4] = 0x00; resp[5] = 3;
  resp[7] = func | 0x80;
  resp[8] = exCode;
  mbClient.write(resp, 9);
}

void handleTelnet() {
  if (!cfg.telnetEnable || !telnetServer) return;

  if (telnetServer->hasClient()) {
    NetworkClient newClient = telnetServer->accept();
    if (!telnetClient || !telnetClient.connected()) {
      if (telnetClient) telnetClient.stop();
      telnetClient = newClient;
      telnetBuf = "";
      telnetClient.println("\r\n" + String(DEVICE_MODEL) + " (FW " + String(FW_VERSION) + ") CLI");
      if (strlen(cfg.telnetPass) > 0) {
        telnetAuthed = false;
        telnetClient.print("Password: ");
      } else {
        telnetAuthed = true;
        printPrompt(telnetClient);
      }
    } else {
      newClient.println("Busy: active Telnet session exists.");
      newClient.stop();
    }
  }

  while (telnetClient && telnetClient.connected() && telnetClient.available()) {
    uint8_t c = telnetClient.read();
    if (c == 0xFF) {
      if (telnetClient.available() >= 2) {
        telnetClient.read();
        telnetClient.read();
      }
      continue;
    }
    if (c == '\r' || c == '\n') {
      if (c == '\r' && telnetClient.peek() == '\n') telnetClient.read();
      if (!telnetAuthed) {
        telnetBuf.trim();
        if (telnetBuf == String(cfg.telnetPass)) {
          telnetAuthed = true;
          telnetClient.println("OK.");
          printPrompt(telnetClient);
        } else {
          telnetClient.print("Invalid password.\r\nPassword: ");
        }
        telnetBuf = "";
      } else {
        handleCliCommand(telnetBuf, telnetClient, true);
        telnetBuf = "";
      }
    } else if (c == 0x08 || c == 0x7F) {
      if (telnetBuf.length() > 0) telnetBuf.remove(telnetBuf.length() - 1);
    } else if (c >= 32 && c <= 126) {
      telnetBuf += (char)c;
    }
  }
}

void setup() {
  loadConfig();

  Serial.begin(cfg.uartBaud);
  delay(300);

  pinMode(PIN_OUT1, OUTPUT);
  pinMode(PIN_OUT2, OUTPUT);
  pinMode(PIN_IN1, INPUT_PULLUP);
  pinMode(PIN_IN2, INPUT_PULLUP);
  pinMode(PIN_LED_STATE, OUTPUT);
  applyOutputs();
  digitalWrite(PIN_LED_STATE, HIGH);

  Network.onEvent(onEthEvent);
  SPI.begin(PIN_W5500_SCK, PIN_W5500_MISO, PIN_W5500_MOSI, PIN_W5500_CS);

  if (!ETH.begin(ETH_PHY_W5500, 1, PIN_W5500_CS, PIN_W5500_INT, PIN_W5500_RST, SPI)) {
    Serial.println("[ERR] W5500 init failed!");
  } else if (!cfg.useDhcp) {
    ETH.config(IPAddress(cfg.ip), IPAddress(cfg.gw), IPAddress(cfg.mask));
  }

  mbServer = new NetworkServer(cfg.modbusPort);
  mbServer->begin();

  if (cfg.telnetEnable) {
    telnetServer = new NetworkServer(cfg.telnetPort);
    telnetServer->begin();
  }

  setupWebServer();

  Serial.println("\r\n" + String(DEVICE_MODEL) + " (FW " + String(FW_VERSION) + ") ready. Type 'help'.");
  printPrompt(Serial);
}

void loop() {
  readInputs();

  if (cfg.watchdogSec > 0 && (outState[0] || outState[1])) {
    if (millis() - lastModbusPacketMs > (unsigned long)cfg.watchdogSec * 1000UL) {
      outState[0] = false;
      outState[1] = false;
      applyOutputs();
    }
  }

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      if (c == '\r' && Serial.peek() == '\n') Serial.read();
      Serial.println();
      handleCliCommand(serialBuf, Serial, false);
      serialBuf = "";
    } else if (c == 0x08 || c == 0x7F) {
      if (serialBuf.length() > 0) {
        serialBuf.remove(serialBuf.length() - 1);
        Serial.print("\b \b");
      }
    } else if (c >= 32 && c <= 126) {
      serialBuf += c;
      Serial.print(c);
    }
  }

  handleTelnet();
  handleModbusTCP();
  webServer.handleClient();

  static unsigned long lastBlink = 0;
  unsigned long blinkInterval = ethConnected ? 1000 : 150;
  if (millis() - lastBlink >= blinkInterval) {
    lastBlink = millis();
    digitalWrite(PIN_LED_STATE, !digitalRead(PIN_LED_STATE));
  }
}
