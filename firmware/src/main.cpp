#include <Arduino.h>
#include <WiFi.h>
#include <esp_eth.h>
#include <esp_eth_netif_glue.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <mqtt_client.h>
#include <time.h>

#include "network.h"

#include <cstdint>
#include <cstring>

namespace {
constexpr char broker[] = "wss://wake.example.com/wake/mqtt";
constexpr char commandTopic[] = "wt32/desktop/wake";
constexpr uint8_t targetMac[] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr time_t minimumValidTime = 1767225600;
constexpr size_t timestampLength = 10;

extern const char rootCertificate[] asm("_binary_isrg_roots_pem_start");

esp_eth_handle_t ethernet = nullptr;
esp_mqtt_client_handle_t mqtt = nullptr;
uint8_t ethernetMac[6];
int64_t lastWakeTimestamp = 0;
uint32_t nextMqttAttempt = 0;

bool sendWake();

void checkSerial() {
    static char line[512];
    static size_t used = 0;
    static bool overflow = false;
    while (Serial.available() > 0) {
        const char item = static_cast<char>(Serial.read());
        if (item == '\n') {
            if (!overflow && used > 0) {
                line[used] = '\0';
                if (strcmp(line, "wake-test") == 0) {
                    sendWake();
                } else {
                    saveNetworkSettings(line);
                }
                memset(line, 0, used);
            }
            overflow = false;
            used = 0;
        } else if (used < sizeof(line) - 1 && item != '\0') {
            line[used++] = item;
        } else {
            overflow = true;
        }
    }
}

bool startEthernet() {
    eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
    macConfig.smi_mdc_gpio_num = 23;
    macConfig.smi_mdio_gpio_num = 18;
    macConfig.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    macConfig.clock_config.rmii.clock_gpio = EMAC_CLK_IN_GPIO;
    eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
    phyConfig.phy_addr = 1;
    phyConfig.reset_gpio_num = 16;

    auto* mac = esp_eth_mac_new_esp32(&macConfig);
    auto* phy = esp_eth_phy_new_lan8720(&phyConfig);
    if (mac == nullptr || phy == nullptr) {
        if (mac != nullptr) {
            mac->del(mac);
        }
        if (phy != nullptr) {
            phy->del(phy);
        }
        return false;
    }
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
    if (esp_eth_driver_install(&config, &ethernet) != ESP_OK) {
        mac->del(mac);
        phy->del(phy);
        return false;
    }
    esp_netif_ip_info_t ip = {};
    IP4_ADDR(&ip.ip, 192, 168, 77, 2);
    IP4_ADDR(&ip.netmask, 255, 255, 255, 252);
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.flags = ESP_NETIF_FLAG_GARP;
    base.ip_info = &ip;
    base.route_prio = 0;
    esp_netif_config_t interfaceConfig = ESP_NETIF_DEFAULT_ETH();
    interfaceConfig.base = &base;
    auto* wired = esp_netif_new(&interfaceConfig);
    auto* glue = wired ? esp_eth_new_netif_glue(ethernet) : nullptr;
    const bool managementReady = glue && esp_netif_attach(wired, glue) == ESP_OK;
    if (!managementReady) {
        Serial.println("Wired management interface initialization failed");
        if (glue) {
            esp_eth_del_netif_glue(glue);
        }
        if (wired) {
            esp_netif_destroy(wired);
        }
    }
    if (esp_eth_ioctl(ethernet, ETH_CMD_G_MAC_ADDR, ethernetMac) != ESP_OK ||
        esp_eth_start(ethernet) != ESP_OK) {
        if (managementReady) {
            esp_eth_del_netif_glue(glue);
            esp_netif_destroy(wired);
        }
        esp_eth_driver_uninstall(ethernet);
        ethernet = nullptr;
        mac->del(mac);
        phy->del(phy);
        return false;
    }
    if (managementReady) {
        beginWiredManagement();
    }
    return true;
}

bool sendWake() {
    if (ethernet == nullptr) {
        Serial.println("Ethernet initialization failed");
        return false;
    }
    uint8_t frame[14 + 6 + 16 * sizeof(targetMac)] = {};
    memset(frame, 0xff, 6);
    memcpy(frame + 6, ethernetMac, sizeof(ethernetMac));
    frame[12] = 0x08;
    frame[13] = 0x42;
    memset(frame + 14, 0xff, 6);
    for (size_t offset = 20; offset < sizeof(frame); offset += sizeof(targetMac)) {
        memcpy(frame + offset, targetMac, sizeof(targetMac));
    }

    const esp_err_t result = esp_eth_transmit(ethernet, frame, sizeof(frame));
    Serial.printf("Wake frame: %s\n", esp_err_to_name(result));
    return result == ESP_OK;
}

void onMqtt(void*, esp_event_base_t, int32_t eventId, void* eventData) {
    const auto event = static_cast<esp_mqtt_event_handle_t>(eventData);
    if (eventId == MQTT_EVENT_CONNECTED) {
        if (esp_mqtt_client_subscribe(event->client, commandTopic, 1) < 0) {
            Serial.println("MQTT subscribe failed");
        }
        return;
    }
    if (eventId == MQTT_EVENT_SUBSCRIBED) {
        Serial.println("Ready for wake commands");
        return;
    }
    if (eventId != MQTT_EVENT_DATA || event->retain ||
        event->topic_len != sizeof(commandTopic) - 1 ||
        event->data_len != timestampLength || event->total_data_len != timestampLength ||
        event->current_data_offset != 0 ||
        memcmp(event->topic, commandTopic, sizeof(commandTopic) - 1) != 0) {
        return;
    }

    int64_t timestamp = 0;
    for (size_t i = 0; i < timestampLength; ++i) {
        const char digit = event->data[i];
        if (digit < '0' || digit > '9') {
            return;
        }
        timestamp = timestamp * 10 + digit - '0';
    }
    const int64_t now = time(nullptr);
    if (timestamp >= now - 30 && timestamp <= now + 5 && timestamp > lastWakeTimestamp &&
        sendWake()) {
        lastWakeTimestamp = timestamp;
    }
}
}

void setup() {
    Serial.setRxBufferSize(1024);
    Serial.begin(115200);
    beginNetwork();
    if (!startEthernet()) {
        Serial.println("Ethernet initialization failed");
    }
    configTime(0, 0, "time.cloudflare.com", "ntp.aliyun.com");
}

void loop() {
    checkSerial();
    serviceNetwork();
    if (mqttPassword()[0] && mqtt == nullptr && WiFi.status() == WL_CONNECTED &&
        static_cast<int32_t>(millis() - nextMqttAttempt) >= 0 &&
        time(nullptr) >= minimumValidTime) {
        nextMqttAttempt = millis() + 5000;
        esp_mqtt_client_config_t config = {};
        config.uri = broker;
        config.username = "wake-board";
        config.password = mqttPassword();
        config.cert_pem = rootCertificate;
        config.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
        mqtt = esp_mqtt_client_init(&config);
        if (mqtt == nullptr) {
            Serial.println("MQTT initialization failed");
        } else if (esp_mqtt_client_register_event(mqtt, MQTT_EVENT_ANY, onMqtt, nullptr) != ESP_OK ||
                   esp_mqtt_client_start(mqtt) != ESP_OK) {
            esp_mqtt_client_destroy(mqtt);
            mqtt = nullptr;
            Serial.println("MQTT start failed");
        }
    }
    delay(10);
}
