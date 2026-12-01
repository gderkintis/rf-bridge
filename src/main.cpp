// Arduino core
#include <Arduino.h>

// C/C++ standard library
#include <algorithm>
#include <time.h>
#include <vector>

// ESP8266 framework libraries
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <Updater.h>
#include <WiFiClientSecure.h>

// Third-party libraries
#include <ArduinoJson.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>
#include <RCSwitch.h>
#include <WebSocketsClient.h>
#include <WebSocketsServer.h>

// Project headers
#include "web_page.h"

// Globals for OTA Update Status
bool otaUpdateInProgress = false;
bool otaUpdateSuccess = false;
String otaUpdateMessage = "";

RCSwitch mySwitch = RCSwitch();
ESP8266WebServer server(80);
WebSocketsServer webSocket = WebSocketsServer(81);

// --- Configuration ---
String currentSSID = "";
String currentPassword = "";

// Define IP_MAX_LEN before it's used in RpcConnection and other places
#define IP_MAX_LEN 16 // For "xxx.xxx.xxx.xxx\0"

const int RF_DATA_PIN = D1;

// CC1101 Status Globals
float currentFrequency = 433.92;
float currentDataRate = 2.8;
float currentBandwidth = 203;
String currentCC1101Mode = "RX";

// --- Multi-RPC Connection Management ---
// Single On-Demand RPC Client
WebSocketsClient rpcClient;
enum RpcTaskStatus { RPC_IDLE, RPC_CONNECTING, RPC_SENDING, RPC_WAITING };
RpcTaskStatus rpcStatus = RPC_IDLE;

enum ActionType : uint8_t {
  ACTION_NONE = 0,
  ACTION_RPC_TOGGLE = 1,
  ACTION_RPC_ON = 2,
  ACTION_RPC_OFF = 3,
  ACTION_HTTP = 4,
  ACTION_RPC_GET_STATUS = 5
};

// New globals for RPC command timeout
unsigned long DeviceCmdSentTime = 0;
unsigned int DeviceCmdIdSent = 0;
uint16_t DeviceCmdOriginatingMappingId = 0; // Store the mapping ID that initiated the command
bool DeviceCmdWaitingForResponse = false;
const unsigned long RPC_CMD_TIMEOUT_MS = 5000; // 5 seconds
const int RPC_CMD_TIMEOUT_STATUS_CODE = -100; // Special timeout command

struct RpcTask {
    char ip[IP_MAX_LEN];
    int switchId;
    uint16_t mappingId;
    ActionType type;
    unsigned int msgId;
};

RpcTask currentRpcTask;
unsigned int globalMsgId = 1;

void onRpcEvent(WStype_t type, uint8_t* payload, size_t length);

void startOnDemandRpc(const char* ip, int switchId, uint16_t mappingId, ActionType type) {
    if (rpcStatus != RPC_IDLE) {
        Serial.println("[RPC] Client busy with another command, skipping task.");
        return;
    }
    
    strncpy(currentRpcTask.ip, ip, IP_MAX_LEN - 1);
    currentRpcTask.switchId = switchId;
    currentRpcTask.mappingId = mappingId;
    currentRpcTask.type = type;
    currentRpcTask.msgId = globalMsgId++;

    Serial.printf("[RPC] Opening on-demand connection to %s\n", ip);
    rpcStatus = RPC_CONNECTING;
    rpcClient.begin(currentRpcTask.ip, 80, "/rpc");
    rpcClient.onEvent(onRpcEvent);
    DeviceCmdSentTime = millis();
    DeviceCmdWaitingForResponse = true;
    DeviceCmdIdSent = currentRpcTask.msgId;
    DeviceCmdOriginatingMappingId = mappingId;
}

// --- Globals for RF Action Mappings ---
int learnModeForMappingIndex = -1; // -1 if not in learn mode, otherwise index of mapping being learned
unsigned long learnModeStartTime = 0; // Timestamp for learn mode activation
const unsigned long LEARN_MODE_TIMEOUT_MS = 30000;
unsigned long lastLearnedRfCode = 0;
unsigned long lastLearnedRfTime = 0;
const unsigned long LEARN_COOLDOWN_MS = 1000;
#define MAX_SUPPORTED_RF_MAPPINGS 25

// --- New RF Action Mapping Structures ---
#define MAX_URL_LEN 48       // Reduced to save RAM for 25 mappings
#define MAX_HEADERS_LEN 32   
#define MAX_JSON_DATA_LEN 48 
#define MAX_HTTP_STEPS_PER_MAPPING 5 // Max number of HTTP commands in a chain for one mapping

enum HttpMethod : uint8_t {
  HTTP_METHOD_GET = 0,
  HTTP_METHOD_POST = 1
};

struct HttpStep {
  HttpMethod method;
  char url[MAX_URL_LEN];
  char headers[MAX_HEADERS_LEN];
  char jsonData[MAX_JSON_DATA_LEN];
  int lastHttpStatusCode;

  HttpStep() : method(HTTP_METHOD_GET), lastHttpStatusCode(0) {
    memset(url, 0, MAX_URL_LEN);
    memset(headers, 0, MAX_HEADERS_LEN);
    memset(jsonData, 0, MAX_JSON_DATA_LEN);
  }
};

struct RfActionMapping {
  uint16_t id; // Unique ID for this mapping, assigned by the server
  unsigned long rfCode;
  ActionType actionType;
  char RPC_IP[IP_MAX_LEN];
  int RPC_SwitchId;
  HttpStep httpSteps[MAX_HTTP_STEPS_PER_MAPPING];
  uint8_t numHttpSteps;
  bool enabled;
  // RPC Status fields for UI badges
  bool rpcConnected;
  bool rpcRelayOn;
  bool rpcStateKnown;

  RfActionMapping() : id(0), rfCode(0), actionType(ACTION_NONE), RPC_SwitchId(0), numHttpSteps(0), enabled(false), rpcConnected(false), rpcRelayOn(false), rpcStateKnown(false) {
    memset(RPC_IP, 0, IP_MAX_LEN);
  }
};

std::vector<RfActionMapping> rfActionMappings; // Dynamic list of mappings

void loadRfMappingsFromFS();
bool saveRfMappingsToFS();
void handleSerialCommands();
void printHelp();
void initialize_cc1101();
bool loadConfiguration();
void saveConfiguration();
void handleRoot();
void handleNotFound();

void setClock();
void parseAndAddHeader(HTTPClient& http, const char* headerLine);
void webSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length); // WebSocket event handler
void sendRpcCommandOnDemand();
void sendDeviceToggleCommand(const char* deviceIp, int switchId, uint16_t originatingMappingId);
void sendDeviceSetCommand(const char* deviceIp, int switchId, bool turnOn, uint16_t originatingMappingId);
void executeActionForRfCode(unsigned long rfCode); // Executes the action for a given mapping index (found by RF code)
void executeConfiguredAction(RfActionMapping& mapping); // Executes a specific pre-found mapping (now takes non-const ref)
void broadcastStatusUpdate(); // Send full status to all WebSocket clients
void broadcastAlert(const String& paneId, const String& message, const String& alertType, int duration = 5000); // Send alert to all WebSocket clients
void handleWebSocketCommand(uint8_t clientNum, const char* action, JsonObject& cmdPayload); // New handler for WS commands
String escapeJsonString(const String& str); // Forward declaration

void handleBackup() {
  time_t now = time(nullptr);
  struct tm timeinfo;
  gmtime_r(&now, &timeinfo);
  char filename[64];
  strftime(filename, sizeof(filename), "attachment; filename=backup-rf-bridge-%Y-%m-%d.json", &timeinfo);

  server.sendHeader("Content-Disposition", filename);

  JsonDocument backupDoc;

  // Load config.json
  File configFile = LittleFS.open("/config.json", "r");
  if (configFile) {
    DeserializationError error = deserializeJson(backupDoc["config"], configFile);
    configFile.close();
    if (error) {
      Serial.printf("Failed to deserialize config.json: %s\n", error.c_str());
      backupDoc["config"].to<JsonObject>();
    }
  } else {
    backupDoc["config"].to<JsonObject>(); // Empty object if file not found
  }

  // Load mappings.json
  File mappingsFile = LittleFS.open("/mappings.json", "r");
  if (mappingsFile) {
    DeserializationError error = deserializeJson(backupDoc["mappings"], mappingsFile);
    mappingsFile.close();
    if (error) {
      Serial.printf("Failed to deserialize mappings.json: %s\n", error.c_str());
      backupDoc["mappings"].to<JsonArray>();
    }
  } else {
    backupDoc["mappings"].to<JsonArray>(); // Empty array if file not found
  }

  // Serialize the combined document to the client with pretty printing
  // Using serializeJsonPretty for ArduinoJson v7+, or serializeJson(doc, output, 2) for v6
  // This will consume more RAM during the backup process.
  String output;
  serializeJsonPretty(backupDoc, output); // Use serializeJsonPretty for human-readable output
  server.send(200, "application/json", output);
}

void handleRestore() {
  server.sendHeader("Connection", "close");
  
  File f = LittleFS.open("/restore.tmp", "r");
  if (!f) {
    server.send(500, "application/json", "{\"success\":false,\"message\":\"Restore file error\"}");
    return;
  }

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, f);
  f.close();
  LittleFS.remove("/restore.tmp");

  if (error) {
    server.send(400, "application/json", "{\"success\":false,\"message\":\"Invalid backup format\"}");
    return;
  }

  if (doc["config"].is<JsonObject>()) {
    File cf = LittleFS.open("/config.json", "w");
    if (cf) { serializeJson(doc["config"], cf); cf.close(); }
  }

  if (doc["mappings"].is<JsonArray>()) {
    File mf = LittleFS.open("/mappings.json", "w");
    if (mf) { serializeJson(doc["mappings"], mf); mf.close(); }
  }

  server.send(200, "application/json", "{\"success\":true,\"message\":\"Configuration restored. Rebooting...\"}");
  
  // Set the flag so the "reconnected" alert is triggered after the device reboots
  File rf = LittleFS.open("/reboot.flag", "w");
  if (rf) rf.close();
  
  delay(1000);
  ESP.restart();
}

void interactiveConfigSetup(); // Forward declaration for interactive setup

// --- Global Variables ---
bool g_justRebootedFromClientCommand = false; // Flag to indicate if reboot was client-initiated

void setup() {
  Serial.begin(9600);
  Serial.println("\nRF Bridge Initializing...");

  // Initialize LittleFS and load settings
  Serial.println("Initializing LittleFS...");
  if (!LittleFS.begin()) {
    Serial.println("LittleFS Mount Failed");
  }

  // Check for client-initiated reboot flag
  if (LittleFS.exists("/reboot.flag")) {
    g_justRebootedFromClientCommand = true;
    LittleFS.remove("/reboot.flag");
  }

  loadRfMappingsFromFS();

  // --- WiFi Setup ---
  WiFi.mode(WIFI_STA);
  bool config_loaded = loadConfiguration();

  initialize_cc1101(); // Initialize CC1101 for reception using loaded configuration
  mySwitch.enableReceive(RF_DATA_PIN);
  bool connected = false;

  if (config_loaded && currentSSID.length() > 0) {
    Serial.println("Attempting to connect with stored configuration...");
    Serial.print("SSID: "); Serial.println(currentSSID);
    WiFi.begin(currentSSID.c_str(), currentPassword.c_str());
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 30) {
      delay(500);
      Serial.print(".");
      attempts++;
    }
    if (WiFi.status() == WL_CONNECTED) {
      connected = true;
    } else {
      Serial.println("\nFailed to connect with stored configuration.");
      WiFi.disconnect(true);
      delay(100);
    }
  }

  if (!connected) {
    interactiveConfigSetup();
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi connected!");
    Serial.print("IP address: ");
    Serial.println(WiFi.localIP());
    setClock();
  } else {
    Serial.println("\nFailed to connect to WiFi. RPC control will not work.");
    Serial.println("Use 'config setup' command or restart to try setup again.");
  }

  // --- Web Server Setup ---
  server.on("/", HTTP_GET, handleRoot);

  // OTA Firmware Update Handler
  server.on("/update", HTTP_POST, []() { // Main handler: called after upload is complete or aborted
    server.sendHeader("Connection", "close"); // Important to close connection before reboot

    // Send JSON response back to the client's XMLHttpRequest
    String jsonResponse = "{";
    jsonResponse += "\"success\":" + String(otaUpdateSuccess ? "true" : "false") + ",";
    jsonResponse += "\"message\":\"" + escapeJsonString(otaUpdateMessage) + "\"";
    jsonResponse += "}";
    server.send(200, "application/json", jsonResponse);

    bool rebootAfterResponse = otaUpdateSuccess;

    // Clear status after sending response
    otaUpdateSuccess = false;
    otaUpdateMessage = "";

    if (rebootAfterResponse) {
      Serial.println("OTA Update successful. Rebooting after sending client response.");
      File f = LittleFS.open("/reboot.flag", "w");
      if (f) f.close();

      Serial.println("OTA: Attempting to gracefully disconnect WebSocket clients before reboot...");
      for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) {
          if (webSocket.clientIsConnected(i)) {
              Serial.printf("OTA: Disconnecting client %u.\n", i);
              webSocket.disconnect(i);
          }
      }
      
      // Allow disconnect frames to be processed and sent
      for(int i=0; i<10; ++i) { // Pump the loop again
          webSocket.loop();
          delay(20); // Small delay, total 200ms for disconnects to go out
      }
      Serial.println("OTA: WebSocket client disconnection attempt complete.");

      delay(1000); // Increased delay to allow the response to be fully sent and seen by client
      ESP.restart();
    } else {
      Serial.println("OTA Update failed or was aborted. Not rebooting.");
    }
  }, []() { // Uploader lambda: called for each chunk and for start/end/abort events
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
      Serial.printf("Firmware Update: %s\n", upload.filename.c_str());
      otaUpdateInProgress = true;
      otaUpdateSuccess = false; // Reset status for new upload
      otaUpdateMessage = "Starting firmware update..."; 

      uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
      if (!Update.begin(maxSketchSpace)) {
        Update.printError(Serial);
        otaUpdateMessage = "Update begin failed: " + Update.getErrorString();
        // otaUpdateSuccess remains false
        otaUpdateInProgress = false; // Mark as failed early
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      if (otaUpdateInProgress) { // Only write if begin was successful
        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
          Update.printError(Serial);
          otaUpdateMessage = "Update write failed: " + Update.getErrorString();
          otaUpdateSuccess = false;
          otaUpdateInProgress = false; // Mark as failed
        }
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (otaUpdateInProgress) { // Only finalize if begin and writes were successful
        if (Update.end(true)) { // true to set the success flag and trigger the update on reboot
          otaUpdateSuccess = true;
          otaUpdateMessage = "Uploaded: " + String(upload.totalSize) + " bytes.";
          Serial.printf("Update Success: %u bytes\n", upload.totalSize);
        } else {
          Update.printError(Serial);
          otaUpdateMessage = "Update end failed: " + Update.getErrorString();
          otaUpdateSuccess = false;
        }
      }
      otaUpdateInProgress = false; // Upload process finished (success or fail)
      Serial.println("Firmware upload process finished (end event).");
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
      otaUpdateMessage = "Firmware upload aborted by client or connection lost.";
      otaUpdateSuccess = false;
      otaUpdateInProgress = false;
      Update.end(false); // Finalize the update process, indicating failure
      Serial.println("Firmware upload aborted.");
    }
  });

  server.onNotFound(handleNotFound);
  server.on("/backup", HTTP_GET, handleBackup);
  server.on("/restore", HTTP_POST, handleRestore, [](){
    HTTPUpload& upload = server.upload();
    static File restoreFile;
    if (upload.status == UPLOAD_FILE_START) {
      restoreFile = LittleFS.open("/restore.tmp", "w");
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      if (restoreFile) restoreFile.write(upload.buf, upload.currentSize);
    } else if (upload.status == UPLOAD_FILE_END) {
      if (restoreFile) restoreFile.close();
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
      if (restoreFile) { restoreFile.close(); LittleFS.remove("/restore.tmp"); }
    }
  });

  server.begin();
  Serial.println("HTTP server started. Access at http://" + WiFi.localIP().toString() + "/");

  webSocket.begin();
  webSocket.onEvent(webSocketEvent);
  Serial.println("WebSocket server started on port 81.");

  Serial.println("Setup complete. Waiting for RF signals or serial commands...");
  Serial.println("Type 'help' for a list of commands.");
}

void setClock() {
  // Set time via NTP, necessary for TLS/SSL certificates
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");

  Serial.print("Waiting for NTP time sync: ");
  time_t now = time(nullptr);
  const unsigned long ntpTimeoutMs = 10000;
  unsigned long startAttemptTime = millis();
  while (now < 8 * 3600 * 2 && (millis() - startAttemptTime) < ntpTimeoutMs) { // A simple check to see if time is plausible
    delay(500);
    Serial.print(".");
    now = time(nullptr);
  }
  Serial.println("");
  if (now < 8 * 3600 * 2) {
    Serial.println("NTP time sync timed out; continuing startup (SNTP will retry in background).");
    return;
  }
  struct tm timeinfo;
  gmtime_r(&now, &timeinfo);
  Serial.print("Current time: ");
  Serial.print(asctime(&timeinfo));
}

void interactiveConfigSetup() {
  Serial.println("\n--- Interactive WiFi Setup ---");
  WiFi.disconnect(true); // Disconnect if previously connected
  delay(100);

  Serial.println("Scanning for WiFi networks...");
  int n = WiFi.scanNetworks();
  Serial.println("Scan complete.");

  if (n == 0) {
    Serial.println("No networks found. Please check your WiFi environment and restart.");
    // Don't return, allow user to manually enter SSID if they know it
  } else {
    Serial.print(n);
    Serial.println(" networks found:");
    for (int i = 0; i < n; ++i) {
      Serial.print(i + 1);
      Serial.print(": ");
      Serial.print(WiFi.SSID(i));
      Serial.print(" (");
      Serial.print(WiFi.RSSI(i));
      Serial.print("dBm) ");
      Serial.println((WiFi.encryptionType(i) == ENC_TYPE_NONE) ? " " : "*");
      delay(10);
    }
  }
  Serial.println();

  String input_ssid = "";
  String input_pass = "";
  while (input_ssid == "") {
    Serial.print("Enter WiFi SSID (or number from scan list): ");
    while (Serial.available() == 0) { delay(50); } // Wait for input
    String selection = Serial.readStringUntil('\n');
    selection.trim();

    int network_num = selection.toInt(); // Try to parse as number
    if (network_num > 0 && network_num <= n) { // User entered a number from the list
      input_ssid = WiFi.SSID(network_num - 1);
      Serial.print("Selected network SSID: "); Serial.println(input_ssid);
    } else if (selection.length() > 0) { // User entered SSID directly
      input_ssid = selection;
      Serial.print("Entered network SSID: "); Serial.println(input_ssid);
    } else {
      Serial.println("Invalid input. Please enter SSID or a number from the list.");
    }
  }

  Serial.print("Enter password for '"); Serial.print(input_ssid); Serial.print("': ");
  while (Serial.available() == 0) { delay(50); } // Wait for input
  input_pass = Serial.readStringUntil('\n');
  input_pass.trim();
  Serial.println("\nPassword received (not echoed).");

  // Device IP and Switch ID are no longer part of this interactive setup. They will be set via the web UI.
  // If a device IP was previously configured for a mapping, it will be retained.

  Serial.print("Attempting to connect to "); Serial.println(input_ssid);
  WiFi.begin(input_ssid.c_str(), input_pass.c_str());
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 60) { // Try for ~30 seconds
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nSuccessfully connected to WiFi!");
    currentSSID = input_ssid;
    currentPassword = input_pass;
    saveConfiguration();
  } else {
    Serial.println("\nFailed to connect. Please check password and try again by restarting.");
    WiFi.disconnect(true);
  }
}

void initialize_cc1101() {
  Serial.println("Configuring CC1101 with current settings for RX mode...");
  pinMode(RF_DATA_PIN, INPUT);
  ELECHOUSE_cc1101.Init();
  ELECHOUSE_cc1101.setModulation(2);
  ELECHOUSE_cc1101.setMHZ(currentFrequency);     // Apply current global frequency
  ELECHOUSE_cc1101.setRxBW(currentBandwidth);  // Apply current global Bandwidth
  ELECHOUSE_cc1101.setDRate(currentDataRate);    // Apply current global Data Rate

  ELECHOUSE_cc1101.setCrc(0);
  ELECHOUSE_cc1101.setCRC_AF(0);
  ELECHOUSE_cc1101.setPktFormat(0);
  ELECHOUSE_cc1101.setPacketLength(2); // Default, might need review for general purpose
  ELECHOUSE_cc1101.setDcFilterOff(0);
  ELECHOUSE_cc1101.setFEC(0);
  ELECHOUSE_cc1101.setPQT(4);
  ELECHOUSE_cc1101.setSyncMode(0);
  ELECHOUSE_cc1101.setAdrChk(0);
  ELECHOUSE_cc1101.setWhiteData(0);

  ELECHOUSE_cc1101.SetRx();
  currentCC1101Mode = "RX"; // Set current mode
  Serial.print("CC1101 configured. Freq: "); Serial.print(currentFrequency,3);
  Serial.print("MHz, Bandwidth: "); Serial.print(currentBandwidth,0);
  Serial.print("kHz, Data Rate: "); Serial.print(currentDataRate,1);
  Serial.println("kBaud. Mode: RX");
}

bool loadConfiguration() {
  File file = LittleFS.open("/config.json", "r");
  if (!file) {
    Serial.println("No configuration file found.");
    return false;
  }
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) return false;

  currentSSID = doc["ssid"] | "";
  currentPassword = doc["pass"] | "";
  currentFrequency = doc["freq"] | 433.92f;
  currentBandwidth = doc["bw"] | 203.0f;
  currentDataRate = doc["rate"] | 2.8f;

  // Validate settings
  if (!(currentFrequency >= 387.000f && currentFrequency <= 464.000f)) currentFrequency = 433.92f;
  if (!(currentDataRate >= 0.6f && currentDataRate <= 600.0f)) currentDataRate = 2.8f;
  bool validBandwidth = false;
  const int allowedBandwidths[] = {58,67,81,101,116,135,162,203,232,270,325,406,464,541,650,812};
  for (int bw : allowedBandwidths) {
    if ((int)currentBandwidth == bw) {
      validBandwidth = true;
      break;
    }
  }
  if (!validBandwidth) currentBandwidth = 203.0f;

  Serial.println("Configuration loaded from LittleFS.");
  return true;
}

void saveConfiguration() {
  Serial.println("Saving configuration to LittleFS...");
  File file = LittleFS.open("/config.json", "w");
  if (!file) return;

  JsonDocument doc;
  doc["ssid"] = currentSSID;
  doc["pass"] = currentPassword;
  doc["freq"] = currentFrequency;
  doc["bw"] = currentBandwidth;
  doc["rate"] = currentDataRate;

  serializeJson(doc, file);
  file.close();
}

void loadRfMappingsFromFS() {
  rfActionMappings.clear();
  File file = LittleFS.open("/mappings.json", "r");
  if (!file) return;

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) return;

  JsonArray array = doc.as<JsonArray>();
  for (JsonObject obj : array) {
    RfActionMapping m;
    m.id = obj["id"];
    m.rfCode = obj["rf"];
    m.actionType = (ActionType)obj["type"].as<int>();
    strncpy(m.RPC_IP, obj["rpc_ip"] | "", IP_MAX_LEN - 1);
    m.RPC_SwitchId = obj["rpc_sid"];
    m.enabled = obj["enabled"];
    JsonArray steps = obj["http_request_chain"];
    m.numHttpSteps = 0;
    for (JsonObject s : steps) {
      if (m.numHttpSteps >= MAX_HTTP_STEPS_PER_MAPPING) break;
      m.httpSteps[m.numHttpSteps].method = (HttpMethod)s["method"].as<int>();
      strncpy(m.httpSteps[m.numHttpSteps].url, s["url"] | "", MAX_URL_LEN - 1);
      strncpy(m.httpSteps[m.numHttpSteps].headers, s["headers"] | "", MAX_HEADERS_LEN - 1);
      strncpy(m.httpSteps[m.numHttpSteps].jsonData, s["jsonData"] | "", MAX_JSON_DATA_LEN - 1);
      m.numHttpSteps++;
    }
    rfActionMappings.push_back(m);
  }
  Serial.printf("Loaded %u mappings from LittleFS.\n", rfActionMappings.size());
}

bool saveRfMappingsToFS() {
  File file = LittleFS.open("/mappings.json", "w");
  if (!file) return false;

  JsonDocument doc;
  JsonArray array = doc.to<JsonArray>();
  for (const auto& mapping : rfActionMappings) {
    JsonObject obj = array.add<JsonObject>();
    obj["id"] = mapping.id;
    obj["rf"] = mapping.rfCode;
    obj["type"] = (int)mapping.actionType;
    obj["rpc_ip"] = mapping.RPC_IP;
    obj["rpc_sid"] = mapping.RPC_SwitchId;
    obj["enabled"] = mapping.enabled;
    JsonArray steps = obj["http_request_chain"].to<JsonArray>();
    for (int j = 0; j < mapping.numHttpSteps; j++) {
      JsonObject s = steps.add<JsonObject>();
      s["method"] = (int)mapping.httpSteps[j].method;
      s["url"] = mapping.httpSteps[j].url;
      s["headers"] = mapping.httpSteps[j].headers;
      s["jsonData"] = mapping.httpSteps[j].jsonData;
    }
  }
  serializeJson(doc, file);
  file.close();
  return true;
}

void parseAndAddHeader(HTTPClient& http, const char* headerLine) {
    if (strlen(headerLine) > 0) {
        String hL(headerLine);
        int cI = hL.indexOf(':');
        if (cI > 0) {
            String hN = hL.substring(0, cI);
            String hV = hL.substring(cI + 1);
            hN.trim();
            hV.trim();
            if (hN.length() > 0 && hV.length() > 0) {
                http.addHeader(hN, hV);
                Serial.printf("      Added Header: '%s: %s'\n", hN.c_str(), hV.c_str());
            }
        }
    }
}

void executeConfiguredAction(RfActionMapping& mapping) { // Changed to non-const reference
    Serial.printf("Executing action for Mapping ID %u: Type %d\n", mapping.id, (int)mapping.actionType);

    if (mapping.actionType == ACTION_RPC_TOGGLE || mapping.actionType == ACTION_RPC_ON || mapping.actionType == ACTION_RPC_OFF || mapping.actionType == ACTION_HTTP) {
        if (WiFi.status() != WL_CONNECTED) {
            Serial.println("WiFi Disconnected. Cannot execute network-dependent action.");
            broadcastAlert("rfControlPane", "WiFi Disconnected. Action for mapping ID " + String(mapping.id) + " not executed.", "danger", 5000);
            return;
        }
        if ((mapping.actionType >= ACTION_RPC_TOGGLE && mapping.actionType <= ACTION_RPC_OFF) && strlen(mapping.RPC_IP) == 0) {
            Serial.printf("Device IP not configured for mapping ID %u. Cannot execute RPC action.\n", mapping.id);
            broadcastAlert("rfControlPane", "Device IP not configured for mapping ID " + String(mapping.id) + ". Action not executed.", "warning", 5000);
            return;
        }
    }

    switch (mapping.actionType) {
        case ACTION_RPC_TOGGLE:
            sendDeviceToggleCommand(mapping.RPC_IP, mapping.RPC_SwitchId, mapping.id);
            break;
        case ACTION_RPC_ON:
            sendDeviceSetCommand(mapping.RPC_IP, mapping.RPC_SwitchId, true, mapping.id);
            break;
        case ACTION_RPC_OFF:
            sendDeviceSetCommand(mapping.RPC_IP, mapping.RPC_SwitchId, false, mapping.id);
            break;
        case ACTION_HTTP:
            Serial.printf("  Action: HTTP Chain with %d steps.\n", mapping.numHttpSteps);
            if (mapping.numHttpSteps == 0) {
                broadcastAlert("rfControlPane", "HTTP Chain action for mapping ID " + String(mapping.id) + " has no steps configured.", "warning", 5000);
                break;
            }
            for (uint8_t i = 0; i < mapping.numHttpSteps && i < MAX_HTTP_STEPS_PER_MAPPING; ++i) {
                HttpStep& step = mapping.httpSteps[i]; // Get a reference to modify lastHttpStatusCode
                if (strlen(step.url) == 0) {
                    Serial.printf("    Step %d: URL is empty. Skipping.\n", i + 1);
                    broadcastAlert("rfControlPane", "HTTP Chain step " + String(i+1) + " for mapping ID " + String(mapping.id) + " has empty URL. Skipped.", "warning", 5000);
                    continue;
                }

                std::unique_ptr<BearSSL::WiFiClientSecure> secureClient;
                std::unique_ptr<WiFiClient> plainClient;
                HTTPClient http;
                String urlStr = String(step.url);

                if (urlStr.startsWith("https")) {
                    // For HTTPS, we use WiFiClientSecure.
                    // setInsecure() is used to bypass certificate validation.
                    // WARNING: This is insecure and makes the connection vulnerable to man-in-the-middle attacks.
                    // For production environments, you should implement certificate validation.
                    secureClient.reset(new BearSSL::WiFiClientSecure());
                    secureClient->setInsecure();
                    // The ESP8266 has limited RAM. The default TLS buffer sizes can be too large,
                    // causing an Out-Of-Memory (OOM) crash. Reducing them is crucial for stability.
                    // 512 bytes for both RX and TX is a common and effective setting.
                    secureClient->setBufferSizes(512, 512);
                    http.begin(*secureClient, urlStr);
                } else {
                    // For standard HTTP
                    plainClient.reset(new WiFiClient());
                    http.begin(*plainClient, urlStr);
                }

                Serial.printf("    Executing Step %d: %s to %s\n", i + 1, (step.method == HTTP_METHOD_GET ? "GET" : "POST"), step.url);
                broadcastAlert("rfControlPane", "HTTP Chain: Step " + String(i+1) + "/" + String(mapping.numHttpSteps) + " (" + (step.method == HTTP_METHOD_GET ? "GET" : "POST") + " to " + String(step.url) + ") for mapping ID " + String(mapping.id) + "...", "info", 0);

                int httpCode = 0;
                parseAndAddHeader(http, step.headers);

                if (step.method == HTTP_METHOD_GET) {
                    httpCode = http.GET();
                } else { // POST
                    if (strlen(step.jsonData) > 0 && strstr(step.headers, "Content-Type") == nullptr) {
                        http.addHeader("Content-Type", "application/json"); // Default to JSON if data exists and no C-T header
                    }
                    httpCode = http.POST(String(step.jsonData));
                }
                step.lastHttpStatusCode = httpCode;

                if (httpCode > 0) {
                    String responsePayload = http.getString();
                    Serial.printf("      HTTP Step %d response code: %d\n      Response: %s\n", i + 1, httpCode, responsePayload.c_str());
                    broadcastAlert("rfControlPane", "HTTP Chain Step " + String(i+1) + " for mapping ID " + String(mapping.id) + " - Code: " + String(httpCode), (httpCode >= 200 && httpCode < 300) ? "success" : "warning", 5000);
                } else {
                    Serial.printf("      HTTP Step %d failed, error: %s\n", i + 1, http.errorToString(httpCode).c_str());
                    broadcastAlert("rfControlPane", "HTTP Chain Step " + String(i+1) + " for mapping ID " + String(mapping.id) + " failed: " + http.errorToString(httpCode), "danger", 5000);
                    http.end();
                    break; 
                }
                http.end();
                yield(); // Allow other tasks to run between steps
            }
            break;
        case ACTION_NONE:
        default:
            Serial.println("  Action: None or unknown.");
            broadcastAlert("rfControlPane", "Action type 'None' or unknown for mapping ID " + String(mapping.id) + ".", "info", 3000);
            break;
    }
    // After action execution, especially if it might change state like lastHttpStatusCode
    broadcastStatusUpdate(); 
}

void executeActionForRfCode(unsigned long rfCode) {
    int foundMappingIndex = -1;
    for (size_t i = 0; i < rfActionMappings.size(); ++i) {
        // For RF-triggered actions, rfCode must be set and non-zero.
        if (rfActionMappings[i].enabled && rfActionMappings[i].rfCode != 0 && rfActionMappings[i].rfCode == rfCode) {
            foundMappingIndex = i;
            break;
        }
    }

    if (foundMappingIndex == -1) {
        return;
    }
    
    // Call the new function
    executeConfiguredAction(rfActionMappings[foundMappingIndex]);
}

void printHelp() {
  Serial.println("\nAvailable commands:");
  Serial.println("  send <rf_code> [repeats] - Transmits EV1527 (24-bit, Protocol 1) RF code.");
  Serial.println("  wifi setup - Initiates interactive WiFi setup.");
  Serial.println("  set freq <frequency_mhz> - Sets CC1101 Frequency (387.000-464.000 MHz).");
  Serial.println("  set bandwidth <bw_khz> - Sets CC1101 Bandwidth (e.g., 101).");
  Serial.println("  set rate <data_rate_kbaud> - Sets CC1101 Data Rate (0.6-600.0 kBaud).");
  Serial.println("  help  - Displays this help message.");
  Serial.println();
}

// Static buffer for serial input
static String serialInputBuffer = "";

void handleSerialCommands() {
  if (Serial.available() > 0) {
    String command = Serial.readStringUntil('\n');
    command.trim();

    if (command.equalsIgnoreCase("help")) {
      printHelp();
    } else if (command.equalsIgnoreCase("wifi setup")) { // This function is blocking, but only called on demand.
      interactiveConfigSetup();
    } else if (command.length() > 0) { // Potential send command or unknown
      String commandCopy = command; // Work with a copy for modification
      commandCopy.toLowerCase(); // Convert to lowercase in-place for command matching

      if (commandCopy.startsWith("send ")) {
        String args = command.substring(5); // Get arguments after "send "
        args.trim();

        unsigned long codeToSend = 0;
        const unsigned int bitLength = 24;    // Fixed for EV1527
        const unsigned int protocol = 1;      // Fixed for EV1527
        unsigned int repeats = 200;      // Updated Default

        // Parse arguments: code [repeats]
        String part;
        int spaceIdx;

        // 1. RF Code (mandatory)
        spaceIdx = args.indexOf(' ');
        if (spaceIdx == -1) { part = args; args = ""; }
        else { part = args.substring(0, spaceIdx); args = args.substring(spaceIdx + 1); args.trim(); }
        
        if (part.length() > 0) {
          codeToSend = strtoul(part.c_str(), nullptr, 10);
        }
        if (codeToSend == 0) {
          Serial.println("Send command error: RF code is missing or invalid (cannot be 0).");
          Serial.println("Usage: send <rf_code> [repeats]"); // No return here, just print error and continue
          return; // Exit if code is invalid
        }
        
        // 2. Repeats (optional)
        if (args.length() > 0) {
          // The rest of the string (if any) is repeats
          part = args;
          if (part.length() > 0) repeats = atoi(part.c_str());
          if (repeats == 0 && part != "0") { // If atoi failed (and input wasn't "0") or input was invalid
            repeats = 200; // Reset to default
          } else if (repeats == 0 && part == "0") { // User explicitly sent 0, which is invalid for repeats
            repeats = 1; // Or handle as an error, but for now, let's set to a minimum sensible value
          }
        }

        Serial.print("Preparing to send RF Code: "); Serial.println(codeToSend);
        Serial.print("  Bit Length: "); Serial.println(bitLength); // Fixed
        Serial.print("  Protocol: "); Serial.println(protocol);   // Fixed
        Serial.print("  Pulse Length: Using protocol default");
        Serial.print("  Repeats: "); Serial.println(repeats);

        // --- CC1101 TX Sequence ---
        mySwitch.disableReceive();

        ELECHOUSE_cc1101.setPktFormat(3);
        ELECHOUSE_cc1101.setGDO0(RF_DATA_PIN); // Configure GDO0 for TX data (actual CC1101 register config for GDO0 function is also needed if this pin is CC1101's GDO0)
        ELECHOUSE_cc1101.setPA(10);          // Set TX power
        ELECHOUSE_cc1101.SetTx(); // Put CC1101 into TX state
        currentCC1101Mode = "TX"; // Update global

        mySwitch.enableTransmit(RF_DATA_PIN);
        mySwitch.setProtocol(protocol);       // Uses default pulse length for protocol 1
        mySwitch.setRepeatTransmit(1);        // We loop manually, so disable internal repeats

        Serial.println("CC1101 configured for Transmitting Data. Sending repeats manually...");

        for (unsigned int i = 0; i < repeats; ++i) {
            mySwitch.send(codeToSend, bitLength); // Send the code one time
            // Serial.print("."); // Optional: print a dot for each transmission for visual feedback
            yield(); // Crucial: Allow ESP8266 background tasks and WDT reset
        }
        Serial.println("\nAll RF Signal repeats sent via Serial.");

        // --- Reset to Receive Mode ---
        mySwitch.disableTransmit(); // Release the transmit pin
        initialize_cc1101();        // Reinitialize CC1101 for receive
        mySwitch.enableReceive(RF_DATA_PIN);
        Serial.println("Transmission complete. Receiver re-enabled.");

        broadcastStatusUpdate();
      } else if (commandCopy.startsWith("set deviceip ")) {
        Serial.println("Global 'set deviceip' command is deprecated. Configure Device IP per RF mapping via UI.");
      } else if (commandCopy.startsWith("set deviceid ")) {
        Serial.println("Global 'set deviceid' command is deprecated. Configure Device Switch ID per RF mapping via UI.");
      } else if (commandCopy.startsWith("set freq ")) {
        String freqStr = command.substring(9); // "set freq ".length() is 9
        freqStr.trim();
        float newFrequency = freqStr.toFloat();

        // Validation: Frequency 387.000 to 464.000 MHz
        if (newFrequency >= 387.000f && newFrequency <= 464.000f) {
            currentFrequency = newFrequency;
            initialize_cc1101(); // Reinitialize with new frequency
            Serial.print("CC1101 Frequency updated via Serial to: "); Serial.print(currentFrequency, 3); Serial.println(" MHz.");
            saveConfiguration(); 
            broadcastAlert("cc1101ConfigPane", "CC1101 Frequency updated via Serial to: " + String(currentFrequency, 3) + " MHz.", "success", 5000);
            broadcastStatusUpdate();
        } else {
            Serial.print("Invalid Frequency '"); Serial.print(freqStr); Serial.println("'. Must be between 387.000 and 464.000 MHz.");
            broadcastAlert("cc1101ConfigPane", "Invalid Frequency '" + escapeJsonString(freqStr) + "'. Must be between 387.000 and 464.000 MHz.", "danger", 5000);
        }
      } else if (commandCopy.startsWith("set bandwidth ")) {
        String bwStr = command.substring(14); // "set bandwidth ".length() is 14
        bwStr.trim();
        int newBandwidthInt = bwStr.toInt();

        // Validation: Check against allowed values
        bool validBandwidth = false;
        int allowedBandwidths[] = {58, 67, 81, 101, 116, 135, 162, 203, 232, 270, 325, 406, 464, 541, 650, 812};
        for (int bw : allowedBandwidths) {
          if (newBandwidthInt == bw) {
            validBandwidth = true;
            break;
          }
        }

        if (validBandwidth) {
            currentBandwidth = (float)newBandwidthInt; // Store as float
            initialize_cc1101(); // Reinitialize with new RX BW
            Serial.print("CC1101 Bandwidth updated via Serial to: "); Serial.print(currentBandwidth, 0); Serial.println(" KHz.");            saveConfiguration(); 
            broadcastAlert("cc1101ConfigPane", "CC1101 Bandwidth updated via Serial to: " + String(currentBandwidth, 0) + " KHz.", "success", 5000);
            broadcastStatusUpdate();
        } else {
            Serial.print("Invalid Bandwidth '"); Serial.print(bwStr); Serial.println("'. Select from allowed values (58, 67, 81, 101, 116, 135, 162, 203, 232, 270, 325, 406, 464, 541, 650, 812).");
            broadcastAlert("cc1101ConfigPane", "Invalid Bandwidth '" + escapeJsonString(bwStr) + "'. Select from allowed values.", "danger", 5000);
        }
      } else if (commandCopy.startsWith("set rate ")) {
        String rateStr = command.substring(9); // "set rate ".length() is 9
        rateStr.trim();
        float newDataRate = rateStr.toFloat();

        // Validation: Data Rate 0.6 to 600.0 kBaud
        if (newDataRate >= 0.6f && newDataRate <= 600.0f) {
            currentDataRate = newDataRate;
            initialize_cc1101(); // Reinitialize with new data rate
            Serial.print("CC1101 Data Rate updated via Serial to: "); Serial.print(currentDataRate, 1); Serial.println(" kBaud.");
            saveConfiguration(); 
            broadcastAlert("cc1101ConfigPane", "CC1101 Data Rate updated via Serial to: " + String(currentDataRate, 1) + " kBaud.", "success", 5000);
            broadcastStatusUpdate();
        } else {
            Serial.print("Invalid Data Rate '"); Serial.print(rateStr); Serial.println("'. Must be between 0.6 and 600.0 kBaud.");
            broadcastAlert("cc1101ConfigPane", "Invalid Data Rate '" + escapeJsonString(rateStr) + "'. Must be between 0.6 and 600.0 kBaud.", "danger", 5000);
        }
      } else { 
        Serial.print("Unknown command: ");
        Serial.println(command);
        printHelp();
      }
    }
  }
}

// Refactored handleSerialCommands to be non-blocking
void handleSerialCommands_NonBlocking() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { // Process on newline or carriage return
      if (serialInputBuffer.length() > 0) {
        String command = serialInputBuffer;
        serialInputBuffer = ""; // Clear buffer for next command
        command.trim();

        if (command.equalsIgnoreCase("help")) {
          printHelp();
        } else if (command.equalsIgnoreCase("wifi setup")) {
          // NOTE: This function contains blocking loops and will halt execution until serial input is received.
          // This is acceptable for an interactive setup function that is not part of the main loop's continuous execution.
          interactiveConfigSetup();
        } else if (command.length() > 0) {
          String commandCopy = command;
          commandCopy.toLowerCase();

          if (commandCopy.startsWith("send ")) {
            String args = command.substring(5);
            args.trim();

            unsigned long codeToSend = 0;
            const unsigned int bitLength = 24;
            const unsigned int protocol = 1;
            unsigned int repeats = 200;

            String part;
            int spaceIdx;

            spaceIdx = args.indexOf(' ');
            if (spaceIdx == -1) { part = args; args = ""; }
            else { part = args.substring(0, spaceIdx); args = args.substring(spaceIdx + 1); args.trim(); }
            
            if (part.length() > 0) {
              codeToSend = strtoul(part.c_str(), nullptr, 10);
            }
            if (codeToSend == 0) {
              Serial.println("Send command error: RF code is missing or invalid (cannot be 0).");
              Serial.println("Usage: send <rf_code> [repeats]");
            } else {
                if (args.length() > 0) {
                  part = args;
                  if (part.length() > 0) repeats = atoi(part.c_str());
                  if (repeats == 0 && part != "0") {
                    repeats = 200;
                  } else if (repeats == 0 && part == "0") {
                    repeats = 1;
                  }
                }

                Serial.print("Preparing to send RF Code: "); Serial.println(codeToSend);
                Serial.print("  Bit Length: "); Serial.println(bitLength);
                Serial.print("  Protocol: "); Serial.println(protocol);
                Serial.print("  Pulse Length: Using protocol default");
                Serial.print("  Repeats: "); Serial.println(repeats);

                mySwitch.disableReceive();
                ELECHOUSE_cc1101.setPktFormat(3);
                ELECHOUSE_cc1101.setGDO0(RF_DATA_PIN);
                ELECHOUSE_cc1101.setPA(10);
                ELECHOUSE_cc1101.SetTx();
                currentCC1101Mode = "TX";

                mySwitch.enableTransmit(RF_DATA_PIN);
                mySwitch.setProtocol(protocol);
                mySwitch.setRepeatTransmit(1); // We loop manually, so disable internal repeats

                Serial.println("CC1101 configured for Transmitting Data. Sending repeats manually...");

                for (unsigned int i = 0; i < repeats; ++i) {
                    mySwitch.send(codeToSend, bitLength);
                    yield();
                }
                Serial.println("\nAll RF Signal repeats sent via Serial.");

                mySwitch.disableTransmit();
                initialize_cc1101();
                mySwitch.enableReceive(RF_DATA_PIN);
                Serial.println("Transmission complete. Receiver re-enabled.");

                broadcastStatusUpdate();
            }
          } else if (commandCopy.startsWith("set deviceip ")) {
            Serial.println("Global 'set deviceip' command is deprecated. Configure Device IP per RF mapping via UI.");
          } else if (commandCopy.startsWith("set deviceid ")) {
            Serial.println("Global 'set deviceid' command is deprecated. Configure Device Switch ID per RF mapping via UI.");
          } else if (commandCopy.startsWith("set freq ")) {
            String freqStr = command.substring(9);
            freqStr.trim();
            float newFrequency = freqStr.toFloat();

            if (newFrequency >= 387.000f && newFrequency <= 464.000f) {
                currentFrequency = newFrequency;
                initialize_cc1101();
                Serial.print("CC1101 Frequency updated via Serial to: "); Serial.print(currentFrequency, 3); Serial.println(" MHz.");
                saveConfiguration(); 
                broadcastAlert("cc1101ConfigPane", "CC1101 Frequency updated via Serial to: " + String(currentFrequency, 3) + " MHz.", "success", 5000);
                broadcastStatusUpdate();
            } else {
                Serial.print("Invalid Frequency '"); Serial.print(freqStr); Serial.println("'. Must be between 387.000 and 464.000 MHz.");
                broadcastAlert("cc1101ConfigPane", "Invalid Frequency '" + escapeJsonString(freqStr) + "'. Must be between 387.000 and 464.000 MHz.", "danger", 5000);
            }
          } else if (commandCopy.startsWith("set bandwidth ")) {
            String bwStr = command.substring(14);
            bwStr.trim();
            int newBandwidthInt = bwStr.toInt();

            bool validBandwidth = false;
            int allowedBandwidths[] = {58, 67, 81, 101, 116, 135, 162, 203, 232, 270, 325, 406, 464, 541, 650, 812};
            for (int bw : allowedBandwidths) {
              if (newBandwidthInt == bw) {
                validBandwidth = true;
                break;
              }
            }

            if (validBandwidth) {
                currentBandwidth = (float)newBandwidthInt;
                initialize_cc1101();
                Serial.print("CC1101 Bandwidth updated via Serial to: "); Serial.print(currentBandwidth, 0); Serial.println(" KHz.");            saveConfiguration(); 
                broadcastAlert("cc1101ConfigPane", "CC1101 Bandwidth updated via Serial to: " + String(currentBandwidth, 0) + " KHz.", "success", 5000);
                broadcastStatusUpdate();
            } else {
                Serial.print("Invalid Bandwidth '"); Serial.print(bwStr); Serial.println("'. Select from allowed values (58, 67, 81, 101, 116, 135, 162, 203, 232, 270, 325, 406, 464, 541, 650, 812).");
                broadcastAlert("cc1101ConfigPane", "Invalid Bandwidth '" + escapeJsonString(bwStr) + "'. Select from allowed values.", "danger", 5000);
            }
          } else if (commandCopy.startsWith("set rate ")) {
            String rateStr = command.substring(9);
            rateStr.trim();
            float newDataRate = rateStr.toFloat();

            if (newDataRate >= 0.6f && newDataRate <= 600.0f) {
                currentDataRate = newDataRate;
                initialize_cc1101();
                Serial.print("CC1101 Data Rate updated via Serial to: "); Serial.print(currentDataRate, 1); Serial.println(" kBaud.");
                saveConfiguration(); 
                broadcastAlert("cc1101ConfigPane", "CC1101 Data Rate updated via Serial to: " + String(currentDataRate, 1) + " kBaud.", "success", 5000);
                broadcastStatusUpdate();
            } else {
                Serial.print("Invalid Data Rate '"); Serial.print(rateStr); Serial.println("'. Must be between 0.6 and 600.0 kBaud.");
                broadcastAlert("cc1101ConfigPane", "Invalid Data Rate '" + escapeJsonString(rateStr) + "'. Must be between 0.6 and 600.0 kBaud.", "danger", 5000);
            }
          } else { 
            Serial.print("Unknown command: ");
            Serial.println(command);
            printHelp();
          }
        }
      }
    } else {
      serialInputBuffer += c;
    }
  }
}

// Helper to escape strings for JSON
String escapeJsonString(const String& str) {
  String escapedStr;
  escapedStr.reserve(str.length() + 8);
  for (size_t i = 0; i < str.length(); ++i) {
    char c = str[i];
    switch (c) {
      case '\\': escapedStr += "\\\\"; break;
      case '"':  escapedStr += "\\\""; break;
      case '\b': escapedStr += "\\b"; break;
      case '\f': escapedStr += "\\f"; break;
      case '\n': escapedStr += "\\n"; break;
      case '\r': escapedStr += "\\r"; break;
      case '\t': escapedStr += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
          escapedStr += buf;
        } else {
          escapedStr += c;
        }
        break;
    }
  }
  return escapedStr;
}

// --- Web Server Handlers ---
void handleRoot() {
  // Send the entire page from the single PROGMEM variable in web_page.h
  server.send_P(200, "text/html", PAGE_HTML);
}

void handleNotFound(){
  server.send(404, "text/plain", "404: Not Found");
}

// --- WebSocket Helper Functions ---
void sendFullStatusToClient(uint8_t clientNum) {
  String wifi_connected_html;
  String wifi_ip_html = "<span class='status-badge badge-muted'>N/A</span>";
  String wifi_mac_html = "<span class='status-badge badge-muted'>N/A</span>";
  String wifi_hostname_html = "<span class='status-badge badge-muted'>N/A</span>";

  if (WiFi.status() == WL_CONNECTED) {
    wifi_connected_html = "<span class='status-badge badge-success'>Connected</span>";
    wifi_ip_html = "<span class='status-badge badge-muted'>" + WiFi.localIP().toString() + "</span>";
    wifi_mac_html = "<span class='status-badge badge-muted'>" + WiFi.macAddress() + "</span>";
    wifi_hostname_html = "<span class='status-badge badge-muted'>" + WiFi.hostname() + "</span>";
  } else {
    wifi_connected_html = "<span class='status-badge badge-danger'>Disconnected</span>";
  }

  String cc1101_freq_html = "<span class='status-badge badge-muted'>" + String(currentFrequency, 2) + " MHz</span>";
  String cc1101_bandwidth_html = "<span class='status-badge badge-muted'>" + String(currentBandwidth, 0) + " KHz</span>";
  String cc1101_rate_html = "<span class='status-badge badge-muted'>" + String(currentDataRate, 1) + " kBaud</span>";
  String cc1101_mode_html = (currentCC1101Mode == "RX") ? "<span class='status-badge badge-success'>RX</span>" : 
                           (currentCC1101Mode == "TX") ? "<span class='status-badge badge-warning'>TX</span>" :
                                                         "<span class='status-badge badge-muted'>" + currentCC1101Mode + "</span>";

  String jsonPayload = "{";
  jsonPayload += "\"wifi-connected-val\":\"" + escapeJsonString(wifi_connected_html) + "\",";
  jsonPayload += "\"wifi-ip-val\":\"" + escapeJsonString(wifi_ip_html) + "\",";
  jsonPayload += "\"wifi-mac-val\":\"" + escapeJsonString(wifi_mac_html) + "\",";
  jsonPayload += "\"wifi-hostname-val\":\"" + escapeJsonString(wifi_hostname_html) + "\",";
  jsonPayload += "\"cc1101-freq-val\":\"" + escapeJsonString(cc1101_freq_html) + "\",";
  jsonPayload += "\"cc1101-bandwidth-val\":\"" + escapeJsonString(cc1101_bandwidth_html) + "\",";
  jsonPayload += "\"cc1101-rate-val\":\"" + escapeJsonString(cc1101_rate_html) + "\",";
  jsonPayload += "\"cc1101-mode-val\":\"" + escapeJsonString(cc1101_mode_html) + "\",";
  jsonPayload += "\"cc1101Frequency_form_val\":\"" + String(currentFrequency, 3) + "\",";
  jsonPayload += "\"cc1101Bandwidth_form_val\":\"" + String(currentBandwidth, 0) + "\",";
  jsonPayload += "\"cc1101DataRate_form_val\":\"" + String(currentDataRate, 1) + "\",";
  jsonPayload += "\"device_switch_id_form_val\":\"0\""; // Default for modal if no specific mapping is loaded, or consider removing if not used globally

  // Add RF Mappings to payload
  jsonPayload += ",\"rf_mappings\":[";
  for (size_t i = 0; i < rfActionMappings.size(); ++i) {
    if (i > 0) jsonPayload += ",";
    const RfActionMapping& mapping = rfActionMappings[i];

    jsonPayload += "{";
    jsonPayload += "\"id\":" + String(mapping.id) + ","; 
    jsonPayload += "\"rf_code\":" + String(mapping.rfCode) + ",";
    jsonPayload += "\"action_type\":" + String((int)mapping.actionType) + ",";
    jsonPayload += "\"RPC_IP\":\"" + escapeJsonString(String(mapping.RPC_IP)) + "\",";
    jsonPayload += "\"RPC_SwitchId\":" + String(mapping.RPC_SwitchId) + ",";
    jsonPayload += "\"rpc_connected\":" + String(mapping.rpcConnected ? "true" : "false") + ",";
    jsonPayload += "\"rpc_relay_on\":" + String(mapping.rpcRelayOn ? "true" : "false") + ",";
    jsonPayload += "\"rpc_state_known\":" + String(mapping.rpcStateKnown ? "true" : "false") + ",";
    jsonPayload += "\"num_http_steps\":" + String(mapping.numHttpSteps) + ",";
    jsonPayload += "\"http_request_chain\":["; // Start of http_request_chain array
    for (uint8_t j = 0; j < mapping.numHttpSteps && j < MAX_HTTP_STEPS_PER_MAPPING; ++j) {
        if (j > 0) jsonPayload += ",";
        const HttpStep& step = mapping.httpSteps[j];
        jsonPayload += "{";
        jsonPayload += "\"method\":" + String(step.method) + ",";
        jsonPayload += "\"url\":\"" + escapeJsonString(String(step.url)) + "\",";
        jsonPayload += "\"headers\":\"" + escapeJsonString(String(step.headers)) + "\",";
        jsonPayload += "\"jsonData\":\"" + escapeJsonString(String(step.jsonData)) + "\",";
        jsonPayload += "\"lastHttpStatusCode\":" + String(step.lastHttpStatusCode);
        jsonPayload += "}";
    }
    jsonPayload += "],"; // End of http_request_chain array
    jsonPayload += "\"enabled\":" + String(mapping.enabled ? "true" : "false");
    jsonPayload += "}";
  }
  jsonPayload += "]";
  jsonPayload += "}";

  String fullJsonResponse = "{\"type\":\"statusUpdate\", \"payload\":" + jsonPayload + "}";
  webSocket.sendTXT(clientNum, fullJsonResponse);
}

void broadcastStatusUpdate() {
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) {
    if (webSocket.clientIsConnected(i)) {
      sendFullStatusToClient(i);
    }
  }
}

void broadcastAlert(const String& paneId, const String& message, const String& alertType, int duration /*= 5000*/) {
  String jsonResponse = "{\"type\":\"alert\", \"payload\":{\"paneId\":\"" + escapeJsonString(paneId) + 
                        "\", \"message\":\"" + escapeJsonString(message) + 
                        "\", \"alertType\":\"" + escapeJsonString(alertType) +
                        "\", \"duration\":" + String(duration) + 
                        "}}";
  webSocket.broadcastTXT(jsonResponse);
}

void loop() {
  server.handleClient();
  webSocket.loop();
  handleSerialCommands_NonBlocking(); // Use the non-blocking version

  // RPC Command Timeout Check
  if (DeviceCmdWaitingForResponse && (millis() - DeviceCmdSentTime > RPC_CMD_TIMEOUT_MS)) {
    Serial.printf("[RPC] Command (MsgID %u, MappingID %u) timed out.\n", DeviceCmdIdSent, DeviceCmdOriginatingMappingId);
    
    // Ensure we only alert once and stop waiting
    DeviceCmdWaitingForResponse = false; 
    broadcastAlert("rfControlPane", "RPC command for Mapping ID " + String(DeviceCmdOriginatingMappingId) + " timed out.", "warning", 5000);
    
    // Mark mapping as disconnected
    for (auto& m : rfActionMappings) {
        if (m.id == currentRpcTask.mappingId) {
            m.rpcConnected = false;
            m.rpcStateKnown = false;
            broadcastStatusUpdate();
            break;
        }
    }

    // Only call disconnect if we aren't already idling
    if (rpcStatus != RPC_IDLE) {
        rpcClient.disconnect();
        rpcStatus = RPC_IDLE;
    }
  }

  // Check for learn mode timeout
  if (learnModeForMappingIndex != -1 && (millis() - learnModeStartTime > LEARN_MODE_TIMEOUT_MS)) {
    Serial.printf("LEARN MODE TIMEOUT for mapping ID %d. No RF signal received.\n", learnModeForMappingIndex);
    broadcastAlert("rfControlPane", "Learn mode timed out for mapping ID " + String(learnModeForMappingIndex) + ".", "warning", 5000);
    learnModeForMappingIndex = -1; // Exit learn mode
    broadcastStatusUpdate(); // Update UI to reflect learn mode ended
  }

  if (mySwitch.available()) {
    unsigned long receivedCode = mySwitch.getReceivedValue();
    unsigned int receivedBitlength = mySwitch.getReceivedBitlength();
    unsigned int receivedProtocol = mySwitch.getReceivedProtocol();


    Serial.print("Received: ");
    Serial.print(receivedCode);
    Serial.print(" / Bitlength: ");
    Serial.print(receivedBitlength);
    Serial.print(" / Protocol: ");
    Serial.println(receivedProtocol);

    if (learnModeForMappingIndex != -1) { // If in learn mode for a specific mapping
      // learnModeForMappingIndex now stores the 'id' of the mapping to learn for.
      if (receivedCode != 0) { // Ensure a valid code is received
        bool foundAndUpdated = false;
        for (size_t i = 0; i < rfActionMappings.size(); ++i) {
          if (rfActionMappings[i].id == (uint16_t)learnModeForMappingIndex) {
            rfActionMappings[i].rfCode = receivedCode;
            // rfActionMappings[i].enabled = true; // Do not auto-enable
            if (saveRfMappingsToFS()) {
                Serial.printf("LEARN MODE DEACTIVATED. New code %lu saved to mapping ID %d.\n", receivedCode, learnModeForMappingIndex);
                broadcastAlert("rfControlPane", "New RF Code (" + String(receivedCode) + ") learned for mapping ID " + String(learnModeForMappingIndex) + " and saved!", "success", 5000);
            } else {
                broadcastAlert("rfControlPane", "Error saving newly learned RF Code for mapping ID " + String(learnModeForMappingIndex) + ".", "danger", 5000);
            }
            foundAndUpdated = true;
            break;
          }
        }
        if (!foundAndUpdated) {
            Serial.printf("Learn mode: Mapping ID %d not found to save RF code.\n", learnModeForMappingIndex);
            broadcastAlert("rfControlPane", "Learn mode error: Mapping ID " + String(learnModeForMappingIndex) + " not found.", "danger", 5000);
        }
        // learnModeForMappingIndex is set to -1 after this block
        // broadcastStatusUpdate() will update the UI
        if (foundAndUpdated) {
          lastLearnedRfCode = receivedCode;
          lastLearnedRfTime = millis();
        }
        mySwitch.resetAvailable(); // Mark this specific signal as handled
        learnModeForMappingIndex = -1;
        broadcastStatusUpdate(); // Update UI
        return; 
      } else {
        Serial.printf("Received invalid code (0) during learn mode for mapping ID %d. Still in learn mode.\n", learnModeForMappingIndex);
      }
    } else { // Normal operation mode
      if (lastLearnedRfCode != 0 && (millis() - lastLearnedRfTime) >= LEARN_COOLDOWN_MS) {
        lastLearnedRfCode = 0;
      }
      if (lastLearnedRfCode != 0 && receivedCode == lastLearnedRfCode) {
        lastLearnedRfTime = millis(); // Suppress repeat frames from the same learn button press
      } else {
        // Iterate through dynamic list to find a match
        for (size_t i = 0; i < rfActionMappings.size(); ++i) {
          yield(); // Allow other tasks to run, especially if many mappings
          if (rfActionMappings[i].enabled && rfActionMappings[i].rfCode != 0 && rfActionMappings[i].rfCode == receivedCode) {
            Serial.printf("Matched RF code %lu from mapping ID %u.\n", receivedCode, rfActionMappings[i].id);
            broadcastAlert("rfControlPane", "Matched RF code (" + String(receivedCode) + ") from mapping ID " + String(rfActionMappings[i].id) + ".", "info", 3000);
            executeActionForRfCode(receivedCode); // Pass RF code to find the mapping again or pass mapping.id
            break; // Found a match, execute and stop checking
          }
        }
      }
    }
    mySwitch.resetAvailable();
  }

  rpcClient.loop();

  yield(); // Allow ESP8266 background tasks to run
}

void sendRpcCommandOnDemand() {
    JsonDocument doc;
    doc["id"] = currentRpcTask.msgId;
    
    if (currentRpcTask.type == ACTION_RPC_TOGGLE) {
        doc["method"] = "Switch.Toggle";
    } else if (currentRpcTask.type == ACTION_RPC_GET_STATUS) {
        doc["method"] = "Switch.GetStatus";
    } else {
        doc["method"] = "Switch.Set";
        doc["params"]["on"] = (currentRpcTask.type == ACTION_RPC_ON);
    }
    doc["params"]["id"] = currentRpcTask.switchId;

    String rpcMessage;
    serializeJson(doc, rpcMessage);
    rpcClient.sendTXT(rpcMessage);
    rpcStatus = RPC_WAITING;
}


void sendDeviceToggleCommand(const char* deviceIp, int switchId, uint16_t originatingMappingId) {
    startOnDemandRpc(deviceIp, switchId, originatingMappingId, ACTION_RPC_TOGGLE);
}

void sendDeviceSetCommand(const char* deviceIp, int switchId, bool turnOn, uint16_t originatingMappingId) {
    startOnDemandRpc(deviceIp, switchId, originatingMappingId, turnOn ? ACTION_RPC_ON : ACTION_RPC_OFF);
}

void onRpcEvent(WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            // Only act if we were actually expecting a connection
            if (rpcStatus != RPC_IDLE) {
                Serial.println("[RPC] Disconnected.");
                rpcStatus = RPC_IDLE;
                DeviceCmdWaitingForResponse = false;
            }
            break;
        case WStype_CONNECTED:
            Serial.printf("[RPC] Connected to: %s\n", (char*)payload);
            sendRpcCommandOnDemand();
            break;
        case WStype_TEXT:
            if (strcmp((const char*)payload, "ping") == 0) {
                rpcClient.sendTXT("pong"); 
                break;
            }

            {
                JsonDocument doc;
                DeserializationError error = deserializeJson(doc, payload, length);
                if (error) {
                    rpcClient.disconnect();
                    break;
                }

                unsigned int responseId = doc["id"].as<unsigned int>();

                if (DeviceCmdWaitingForResponse && responseId == DeviceCmdIdSent) {
                    DeviceCmdWaitingForResponse = false;
                    if (doc["error"].is<JsonObject>()) {
                        String errorMsg = doc["error"]["message"].as<String>();
                        broadcastAlert("rfControlPane", "RPC Error: " + errorMsg, "danger", 5000);
                    } else {
                        // Update mapping state based on result
                        for (auto& m : rfActionMappings) {
                            if (m.id == currentRpcTask.mappingId) {
                                m.rpcConnected = true;
                                m.rpcStateKnown = true;
                                JsonObject result = doc["result"];
                                if (result["output"].is<bool>()) m.rpcRelayOn = result["output"];
                                else if (result["ison"].is<bool>()) m.rpcRelayOn = result["ison"];
                                else if (result["was_on"].is<bool>()) m.rpcRelayOn = !result["was_on"]; // For toggle responses
                                
                                broadcastStatusUpdate();
                                break;
                            }
                        }
                        broadcastAlert("rfControlPane", "RPC Success (ID " + String(currentRpcTask.mappingId) + ")", "success", 3000);
                    }
                }
                // Clean up after handling the response
                rpcClient.disconnect();
            }
            break;
        case WStype_PONG:
            break;
        case WStype_ERROR: 
            if (rpcStatus != RPC_IDLE) {
                if (payload && length > 0) {
                    Serial.printf("[RPC] Error: %.*s\n", (int)length, (const char*)payload);
                } else {
                    Serial.println("[RPC] Error: unknown");
                }
                rpcClient.disconnect();
                rpcStatus = RPC_IDLE;
                DeviceCmdWaitingForResponse = false;
            }
            break;
        default: break;
    }
}

void webSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            Serial.printf("[WebSocket] [ID: %u] Disconnected!\n", num);
            break;
        case WStype_CONNECTED: {
            IPAddress ip = webSocket.remoteIP(num);
            Serial.printf("[WebSocket] [ID: %u] Client IP: %s connected\n", num, ip.toString().c_str());
            // Send current status to the newly connected client
            sendFullStatusToClient(num);

            // If the device was just rebooted by a client command, send a specific alert
            if (g_justRebootedFromClientCommand) {
                String reconnectedAlertJson = "{\"type\":\"alert\", \"payload\":{\"paneId\":\"systemMaintenancePane\","
                                         "\"message\":\"Device has reconnected.\",\"alertType\":\"success\",\"duration\":5000}}";
                if (webSocket.sendTXT(num, reconnectedAlertJson)) {
                    Serial.printf("[WebSocket] [ID: %u] Sent 'Device has reconnected.' alert.\n", num);
                } else {
                    Serial.printf("[WebSocket] [ID: %u] Failed to send 'Device has reconnected.' alert.\n", num);
                }
                g_justRebootedFromClientCommand = false; 
            }
            }
            break;
        case WStype_TEXT:
            { // Scope for StaticJsonDocument
                JsonDocument doc; // ArduinoJson v7+ uses JsonDocument
                DeserializationError error = deserializeJson(doc, payload, length);

                if (error) {
                    Serial.printf("[WebSocket] [ID: %u] deserializeJson() failed: %s\n", num, error.c_str());
                    broadcastAlert("global", "Invalid command format received.", "danger", 5000);
                    return;
                }

                const char* msgType = doc["type"];
                if (msgType && strcmp(msgType, "command") == 0) {
                    const char* action = doc["action"].as<const char*>();
                    JsonObject cmdPayload = doc["payload"]; // If no payload, cmdPayload.isNull() will be true
                    handleWebSocketCommand(num, action, cmdPayload);
                }
            }
            break;
        case WStype_BIN:
            Serial.printf("[WebSocket] [ID: %u] get binary length: %u\n", num, length);
            break;
        case WStype_PING:
            // Library automatically sends PONG
            break;
        case WStype_PONG:
            break;
        case WStype_ERROR:
        case WStype_FRAGMENT_TEXT_START:
        case WStype_FRAGMENT_BIN_START:
        case WStype_FRAGMENT:
        case WStype_FRAGMENT_FIN:
        default:
            Serial.printf("[WebSocket] [ID: %u] Unknown WStype: %d\n", num, type);
            break;
    }
}

void handleWebSocketCommand(uint8_t clientNum, const char* action, JsonObject& payload) {
    if (!action) {
        broadcastAlert("global", "Command action missing.", "danger", 5000);
        return;
    }
    Serial.printf("[WebSocket] [ID: %u] Processing WebSocket command: %s\n", clientNum, action);

    if (strcmp(action, "learnForMappingIndex") == 0) {
        if (payload["index"].isNull() || !payload["index"].is<int>()) {
            broadcastAlert("rfControlPane", "Missing or invalid ID for learn command.", "danger", 5000); return;
        }
        int mapping_id_to_learn = payload["index"].as<int>();
        bool id_exists = false;
        for(const auto& map_item : rfActionMappings) {
            if (map_item.id == (uint16_t)mapping_id_to_learn) {
                id_exists = true;
                break;
            }
        }
        if (id_exists) {
            learnModeForMappingIndex = mapping_id_to_learn; // Store the actual ID
            learnModeStartTime = millis();
            Serial.printf("LEARN MODE ACTIVATED via WebSocket for mapping ID %d. Send RF signal.\n", mapping_id_to_learn);
            broadcastAlert("rfControlPane", "Learn mode activated for mapping ID " + String(mapping_id_to_learn) + ". Send RF signal now!", "info", 0); // Sticky
            broadcastStatusUpdate(); // Update UI to reflect learn mode active (if UI supports it)
        } else {
            broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id_to_learn) + " not found for learn command.", "danger", 5000);
        }
    } else if (strcmp(action, "addRfMapping") == 0 || strcmp(action, "editRfMapping") == 0) {
        bool isEdit = strcmp(action, "editRfMapping") == 0;
        int mapping_id = -1;

        if (isEdit) {
            if (payload["id"].isNull() || !payload["id"].is<int>() || payload["id"].as<int>() <= 0) {
                broadcastAlert("rfControlPane", "Missing or invalid mapping ID for edit.", "danger", 5000);
                return;
            }
            mapping_id = payload["id"].as<int>();
            bool found = false;
            for (size_t i = 0; i < rfActionMappings.size(); ++i) {
                if (rfActionMappings[i].id == (uint16_t)mapping_id) {
                    rfActionMappings[i].actionType = (ActionType)payload["action_type"].as<int>();
                    strncpy(rfActionMappings[i].RPC_IP, payload["RPC_IP"] | "", IP_MAX_LEN - 1);
                    rfActionMappings[i].RPC_IP[IP_MAX_LEN - 1] = '\0';
                    rfActionMappings[i].RPC_SwitchId = payload["RPC_SwitchId"] | 0;
                    rfActionMappings[i].rpcConnected = false;
                    rfActionMappings[i].rpcRelayOn = false;
                    rfActionMappings[i].rpcStateKnown = false;
                    rfActionMappings[i].numHttpSteps = 0;
                    for (uint8_t s = 0; s < MAX_HTTP_STEPS_PER_MAPPING; ++s) {
                        rfActionMappings[i].httpSteps[s].lastHttpStatusCode = 0;
                    }
                    if (payload["http_request_chain"].is<JsonArray>()) {
                        JsonArray stepsArray = payload["http_request_chain"].as<JsonArray>();
                        uint8_t stepCount = 0;
                        for (JsonVariant step_v : stepsArray) {
                            if (stepCount >= MAX_HTTP_STEPS_PER_MAPPING) break;
                            JsonObject stepObj = step_v.as<JsonObject>();
                            rfActionMappings[i].httpSteps[stepCount].method = (HttpMethod)stepObj["method"].as<int>();
                            strncpy(rfActionMappings[i].httpSteps[stepCount].url, stepObj["url"] | "", MAX_URL_LEN - 1); rfActionMappings[i].httpSteps[stepCount].url[MAX_URL_LEN - 1] = '\0';
                            strncpy(rfActionMappings[i].httpSteps[stepCount].headers, stepObj["headers"] | "", MAX_HEADERS_LEN - 1); rfActionMappings[i].httpSteps[stepCount].headers[MAX_HEADERS_LEN - 1] = '\0';
                            strncpy(rfActionMappings[i].httpSteps[stepCount].jsonData, stepObj["jsonData"] | "", MAX_JSON_DATA_LEN - 1); rfActionMappings[i].httpSteps[stepCount].jsonData[MAX_JSON_DATA_LEN - 1] = '\0';
                            stepCount++;
                        }
                        rfActionMappings[i].numHttpSteps = stepCount;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id) + " not found for edit.", "danger", 5000);
                return;
            }
        } else { // Add new mapping
            if (rfActionMappings.size() >= MAX_SUPPORTED_RF_MAPPINGS) { 
                 broadcastAlert("rfControlPane", "Cannot add new mapping: Max " + String(MAX_SUPPORTED_RF_MAPPINGS) + " mappings supported.", "warning", 5000);
                 return;
            }

            // Find the lowest available ID
            uint16_t newIdToAssign = 1;
            bool idFound = false;
            if (rfActionMappings.empty()) {
                newIdToAssign = 1; // Start with 1 if empty
            } else {
                // Sort by ID to easily find gaps or the next sequential ID
                std::sort(rfActionMappings.begin(), rfActionMappings.end(), [](const RfActionMapping& a, const RfActionMapping& b) {
                    return a.id < b.id;
                });
                for (size_t i = 0; i < rfActionMappings.size(); ++i) {
                    if (rfActionMappings[i].id != (uint16_t)(i + 1)) {
                        newIdToAssign = i + 1;
                        idFound = true;
                        break;
                    }
                }
                if (!idFound) { // All IDs are sequential, use the next one
                    newIdToAssign = rfActionMappings.size() + 1;
                }
            }

            // Use emplace_back to create the mapping directly in the vector's heap memory
            // instead of the stack, avoiding a 1KB stack allocation that causes crashes.
            rfActionMappings.emplace_back();
            RfActionMapping& newMapping = rfActionMappings.back();

            newMapping.id = newIdToAssign;
            // Explicitly set actionType from payload, with a check
            if (payload["action_type"].is<int>()) {
                newMapping.actionType = (ActionType)payload["action_type"].as<int>();
            } else {
                newMapping.actionType = ACTION_NONE; // Fallback, though payload should always have it
                Serial.println("Warning: 'action_type' missing or not an int in addRfMapping payload.");
            }

            strncpy(newMapping.RPC_IP, payload["RPC_IP"] | "", IP_MAX_LEN - 1);
            newMapping.RPC_IP[IP_MAX_LEN - 1] = '\0';
            newMapping.RPC_SwitchId = payload["RPC_SwitchId"] | 0;
            newMapping.rfCode = 0; // Learned separately
            
            newMapping.numHttpSteps = 0;
            if (payload["http_request_chain"].is<JsonArray>()) {
                JsonArray stepsArray = payload["http_request_chain"].as<JsonArray>();
                for (JsonVariant step_v : stepsArray) {
                    if (newMapping.numHttpSteps >= MAX_HTTP_STEPS_PER_MAPPING) break;
                    JsonObject stepObj = step_v.as<JsonObject>();
                    newMapping.httpSteps[newMapping.numHttpSteps].method = (HttpMethod)stepObj["method"].as<int>();
                    strncpy(newMapping.httpSteps[newMapping.numHttpSteps].url, stepObj["url"] | "", MAX_URL_LEN - 1); newMapping.httpSteps[newMapping.numHttpSteps].url[MAX_URL_LEN - 1] = '\0';
                    strncpy(newMapping.httpSteps[newMapping.numHttpSteps].headers, stepObj["headers"] | "", MAX_HEADERS_LEN - 1); newMapping.httpSteps[newMapping.numHttpSteps].headers[MAX_HEADERS_LEN - 1] = '\0';
                    strncpy(newMapping.httpSteps[newMapping.numHttpSteps].jsonData, stepObj["jsonData"] | "", MAX_JSON_DATA_LEN - 1); newMapping.httpSteps[newMapping.numHttpSteps].jsonData[MAX_JSON_DATA_LEN - 1] = '\0';
                    newMapping.numHttpSteps++;
                }
            }

            if (payload["enabled"].is<bool>()) { // If client sends it (e.g. for add)
                newMapping.enabled = payload["enabled"].as<bool>();
            } else { // Default for add if not provided
                newMapping.enabled = true; 
            }
            mapping_id = newMapping.id; // For the alert message
        }

        if (saveRfMappingsToFS()) {
            Serial.printf("Mapping ID %d %s successfully.\n", mapping_id, isEdit ? "edited" : "added");
            broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id) + (isEdit ? " edited." : " added."), "success", 3000);
            broadcastStatusUpdate();
        } else {
            broadcastAlert("rfControlPane", "Error saving mapping ID " + String(mapping_id) + ".", "danger", 5000);
        }
    } else if (strcmp(action, "deleteRfMapping") == 0) {
        if (payload["index"].isNull() || !payload["index"].is<int>()) {
            broadcastAlert("rfControlPane", "Missing or invalid index for delete command.", "danger", 5000); return;
        }
        uint16_t id_to_delete = payload["index"].as<uint16_t>(); // This is mapping.id
        bool deleted = false;
        for (auto it = rfActionMappings.begin(); it != rfActionMappings.end(); ++it) {
            if (it->id == id_to_delete) {
                rfActionMappings.erase(it);
                deleted = true;
                break;
            }
        }
        if (deleted) {
             if (saveRfMappingsToFS()) {
                Serial.printf("Mapping ID %u deleted successfully.\n", id_to_delete);
                broadcastAlert("rfControlPane", "Mapping ID " + String(id_to_delete) + " deleted.", "success", 3000);
                broadcastStatusUpdate();
            } else {
                broadcastAlert("rfControlPane", "Error saving after deleting mapping ID " + String(id_to_delete) + ".", "danger", 5000);
            }
        } else {
            broadcastAlert("rfControlPane", "Mapping ID " + String(id_to_delete) + " not found for delete.", "danger", 5000);
        }
    } else if (strcmp(action, "toggleEnableRfMapping") == 0) {
        if (payload["id"].isNull() || !payload["id"].is<int>()) {
            broadcastAlert("rfControlPane", "Missing ID for toggle enable command.", "danger", 5000); return;
        }
        uint16_t mapping_id_to_toggle = payload["id"].as<uint16_t>();
        bool found_and_toggled = false;
        for (size_t i = 0; i < rfActionMappings.size(); ++i) {
            if (rfActionMappings[i].id == mapping_id_to_toggle) {
                rfActionMappings[i].enabled = !rfActionMappings[i].enabled;
                if (saveRfMappingsToFS()) {
                    Serial.printf("Mapping ID %u enabled state toggled to: %s\n", mapping_id_to_toggle, rfActionMappings[i].enabled ? "Enabled" : "Disabled");
                    broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id_to_toggle) + " is now " + (rfActionMappings[i].enabled ? "Enabled." : "Disabled."), "success", 3000);
                    broadcastStatusUpdate();
                } else {
                    broadcastAlert("rfControlPane", "Error saving toggle for mapping ID " + String(mapping_id_to_toggle) + ".", "danger", 5000);
                    rfActionMappings[i].enabled = !rfActionMappings[i].enabled; // Revert in memory if save failed
                }
                found_and_toggled = true;
                break;
            }
        }
        if (!found_and_toggled) {
            broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id_to_toggle) + " not found for toggle enable.", "danger", 5000);
        }
    } else if (strcmp(action, "sendRfCode") == 0) {
        if (payload["code"].isNull()) {
            broadcastAlert("rfControlPane", "RF code missing for send command.", "danger", 5000);
            return;
        }
        unsigned long codeToSend = payload["code"].as<unsigned long>();
        unsigned int repeats = payload["repeats"].is<unsigned int>() ? payload["repeats"].as<unsigned int>() : 200; // Default if not provided or invalid type
        if (repeats == 0) repeats = 200; // Default if 0 or invalid (was 10, changed to 200 for consistency)

        if (codeToSend == 0) {
            broadcastAlert("rfControlPane", "Invalid RF code (0).", "danger", 5000);
            return;
        }
        Serial.print("WebSocket request to send RF Code: "); Serial.print(codeToSend);
        Serial.print(", Repeats: "); Serial.println(repeats);

        mySwitch.disableReceive();
        ELECHOUSE_cc1101.setPktFormat(3);
        ELECHOUSE_cc1101.setGDO0(RF_DATA_PIN);
        ELECHOUSE_cc1101.setPA(10);
        ELECHOUSE_cc1101.SetTx();
        currentCC1101Mode = "TX";
        broadcastStatusUpdate(); // Show TX mode immediately

        mySwitch.enableTransmit(RF_DATA_PIN);
        mySwitch.setProtocol(1);
        mySwitch.setRepeatTransmit(1);
        for (unsigned int i = 0; i < repeats; ++i) {
            mySwitch.send(codeToSend, 24);
            yield();
        }
        mySwitch.disableTransmit();
        initialize_cc1101(); // Resets to RX
        mySwitch.enableReceive(RF_DATA_PIN);
        Serial.println("All RF Signal repeats sent via WebSocket. Receiver re-enabled.");
        
        broadcastAlert("rfControlPane", "RF code " + String(codeToSend) + " sent " + String(repeats) + " times.", "success", 5000);
        broadcastStatusUpdate(); // Show RX mode and other statuses

    } else if (strcmp(action, "executeActionById") == 0) {
        if (payload["id"].isNull() || !payload["id"].is<int>()) {
            broadcastAlert("rfControlPane", "Missing mapping ID for execute command.", "danger", 5000); return;
        }
        uint16_t mapping_id_to_execute = payload["id"].as<uint16_t>();
        bool found_mapping = false;
        for (size_t i = 0; i < rfActionMappings.size(); ++i) { // Changed to indexed loop
            if (rfActionMappings[i].id == mapping_id_to_execute) { // Iterate with index to get a non-const ref
                found_mapping = true;
                if (rfActionMappings[i].enabled) {
                    Serial.printf("WebSocket: Executing action for mapping ID %u (RF Code: %lu)\n", rfActionMappings[i].id, rfActionMappings[i].rfCode);
                    executeConfiguredAction(rfActionMappings[i]); // Pass by non-const reference
                } else {
                    broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id_to_execute) + " is not enabled.", "warning", 5000);
                }
                break;
            }
        }
        if (!found_mapping) {
            broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id_to_execute) + " not found for execution.", "danger", 5000);
        }
    } else if (strcmp(action, "performDeviceToggle") == 0) {
        if (payload["id"].isNull() || !payload["id"].is<int>()) {
            broadcastAlert("rfControlPane", "Missing mapping ID for Device Toggle.", "danger", 5000); return;
        }
        uint16_t mapping_id = payload["id"].as<uint16_t>();
        bool found = false;
        for (const auto& mapping : rfActionMappings) {
            if (mapping.id == mapping_id) {
                found = true;
                if (mapping.enabled && mapping.actionType == ACTION_RPC_TOGGLE && strlen(mapping.RPC_IP) > 0) {
                    Serial.printf("WebSocket: Performing Device Toggle for mapping ID %u, IP: %s, Switch ID: %d\n", mapping.id, mapping.RPC_IP, mapping.RPC_SwitchId);
                    sendDeviceToggleCommand(mapping.RPC_IP, mapping.RPC_SwitchId, mapping.id);
                } else {
                    broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id) + " is not enabled for Device Toggle or Device IP is missing.", "warning", 5000);
                }
                break;
            }
        }
        if (!found) {
            broadcastAlert("rfControlPane", "Mapping ID " + String(mapping_id) + " not found for Device Toggle.", "danger", 5000);
        }

    } else if (strcmp(action, "setCc1101Frequency") == 0) {
        if (payload["frequency"].isNull()) { broadcastAlert("cc1101ConfigPane", "Missing frequency.", "danger", 5000); return; }
        float newFrequency = payload["frequency"].as<float>();
        if (newFrequency >= 387.000f && newFrequency <= 464.000f) {
            currentFrequency = newFrequency; initialize_cc1101(); saveConfiguration();
            broadcastAlert("cc1101ConfigPane", "CC1101 Freq updated: " + String(currentFrequency, 3) + " MHz.", "success", 5000);
            broadcastStatusUpdate();
        } else { broadcastAlert("cc1101ConfigPane", "Invalid Freq. Must be 387-464 MHz.", "danger", 5000); }
    } else if (strcmp(action, "setCc1101Bandwidth") == 0) {
        if (payload["bandwidth"].isNull()) { broadcastAlert("cc1101ConfigPane", "Missing bandwidth value.", "danger", 5000); return; }
        int newBandwidthInt = payload["bandwidth"].as<int>();
        bool validBandwidth = false; int allowedBandwidths[] = {58,67,81,101,116,135,162,203,232,270,325,406,464,541,650,812};
        for (int bw : allowedBandwidths) if (newBandwidthInt == bw) { validBandwidth = true; break; }
        if (validBandwidth) {
            currentBandwidth = (float)newBandwidthInt; initialize_cc1101(); saveConfiguration();
            broadcastAlert("cc1101ConfigPane", "CC1101 Bandwidth updated: " + String(currentBandwidth, 0) + " KHz.", "success", 5000);
            broadcastStatusUpdate();
        } else { broadcastAlert("cc1101ConfigPane", "Invalid Bandwidth.", "danger", 5000); }
    } else if (strcmp(action, "setCc1101DataRate") == 0) {
        if (payload["data_rate"].isNull()) { broadcastAlert("cc1101ConfigPane", "Missing data rate.", "danger", 5000); return; }
        float newDataRate = payload["data_rate"].as<float>();
        if (newDataRate >= 0.6f && newDataRate <= 600.0f) {
            currentDataRate = newDataRate; initialize_cc1101(); saveConfiguration();
            broadcastAlert("cc1101ConfigPane", "CC1101 Data Rate updated: " + String(currentDataRate, 1) + " kBaud.", "success", 5000);
            broadcastStatusUpdate();
        } else { broadcastAlert("cc1101ConfigPane", "Invalid Data Rate. Must be 0.6-600.0 kBaud.", "danger", 5000);}
    } else if (strcmp(action, "rebootDevice") == 0) {
        Serial.println("Reboot command received via WebSocket. Rebooting...");
        broadcastAlert("systemMaintenancePane", "Reboot command received. Device is rebooting...", "warning", 0); // Sticky

        // Allow the alert to be processed and sent by pumping the WebSocket loop
        for(int i=0; i<5; ++i) {
            webSocket.loop();
            delay(10); // Small delay, total 50ms
        }

        Serial.println("Attempting to gracefully disconnect WebSocket clients before reboot...");
        for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) {
            if (webSocket.clientIsConnected(i)) {
                Serial.printf("Disconnecting client %u.\n", i);
                webSocket.disconnect(i);
            }
        }
        
        // Allow disconnect frames to be processed and sent
        for(int i=0; i<10; ++i) { // Pump the loop again
            webSocket.loop();
            delay(20);
        }

        File f = LittleFS.open("/reboot.flag", "w");
        if (f) f.close();

        Serial.println("Proceeding with ESP.restart() after a final delay.");
        delay(1000); // Original delay, also allows clients to process the close frame
        ESP.restart();
    } else {
        Serial.printf("[WebSocket] [ID: %u] Unknown WebSocket command action: %s\n", clientNum, action);
        String unknownCmdMsg = "Unknown command action: " + String(action);
        // Construct JSON with duration for the alert about unknown command
        String alertJson = "{\"type\":\"alert\", \"payload\":{\"paneId\":\"global\",\"message\":\"" + escapeJsonString(unknownCmdMsg) + "\",\"alertType\":\"danger\",\"duration\":5000}}";
        webSocket.sendTXT(clientNum, alertJson.c_str());
    }
}