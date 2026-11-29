//==============================================================
// SNMP_FOR_DC_UPS
// Release : R11.2
// File    : mqtt.cpp
//==============================================================
// Реализация MQTT-клиента (PubSubClient, MQTT 3.1.1, TCP 1883).
//
// Что публикуется:
//   <base>/status       — JSON состояния ИБП (retain): сразу при
//                         подключении, при смене состояния и
//                         периодически с заданным интервалом;
//   <base>/event        — JSON каждого события ([EVT] из логгера):
//                         категория, результат, текст, снимок
//                         напряжений и состояния;
//   <base>/availability — online / offline (retain + LWT брокера).
//
// Архитектура (чтобы не навредить основному циклу):
//   * события не публикуются синхронно из loggerEvent(), а кладутся
//     в небольшую очередь (8 записей) — отправка идёт в mqttLoop(),
//     поэтому сетевые задержки не тормозят ADC/SNMP/web;
//   * собственные сообщения модуля выводятся только в UART
//     (DbgInfo/DbgWarn) — они не порождают новых событий и
//     новых публикаций (защита от рекурсии);
//   * переподключение с нарастающей паузой 5...60 с, таймауты
//     TCP-connect и ожидания CONNACK — по 3 с, чтобы loop() не
//     подвисал на недоступном брокере;
//   * буфер PubSubClient увеличен до 1400 байт: статусный JSON
//     заметно больше стандартных 256 байт.
//
// История:
//   R11.0: модуль создан.
//   R11.1: исправлен дубль публикации <base>/status сразу после
//          подключения: now брался ДО блокирующего mqConnect(),
//          а s_lastStatMs выставлялся уже ПОСЛЕ него, поэтому
//          now - s_lastStatMs переполнялось (unsigned) и проверка
//          периода срабатывала мгновенно. Теперь now обновляется
//          после успешного коннекта.
//   R11.2: тест из дашборда больше не публикует status дважды
//          (его уже публикует mqConnect()); перед тестовым
//          переподключением публикуется availability=offline,
//          иначе подписчик видел online без предшествующего offline
//          (DISCONNECT чистый, LWT брокера не срабатывает).
//==============================================================

#include "mqtt.h"
#include "config.h"
#include "debug.h"
#include "logger.h"
#include "system.h"
#include "ups.h"
#include "wifi.h"
#include "ntp.h"
#include "wol.h"
#include "telegram.h"
#include "email.h"
#include <WiFiClient.h>
#include <PubSubClient.h>

//--------------------------------------------------------------
// Константы модуля
//--------------------------------------------------------------
#define MQ_CONNECT_TIMEOUT_S    3         // таймаут TCP-connect, сек
#define MQ_SOCKET_TIMEOUT_S     3         // таймаут ожидания CONNACK, сек
#define MQ_KEEPALIVE_S         30         // MQTT keepalive, сек
#define MQ_BUFFER_SIZE       1400         // буфер PubSubClient, байт
#define MQ_RETRY_MIN_MS      5000UL       // первая пауза перед повтором
#define MQ_RETRY_MAX_MS     60000UL       // максимальная пауза перед повтором
#define MQ_QUEUE_SIZE           8         // размер очереди событий
#define MQ_PUBLISH_PER_LOOP     4         // сколько событий шлём за один круг
#define MQ_LWT_OFFLINE    "offline"       // LWT-сообщение брокера
#define MQ_AVAIL_ONLINE   "online"        // статус «на связи»

//--------------------------------------------------------------
// Внутреннее состояние модуля
//--------------------------------------------------------------
static WiFiClient   *s_net  = nullptr;    // TCP-транспорт
static PubSubClient *s_mqtt = nullptr;    // MQTT-клиент
static Config        s_cfg;               // копия конфигурации

static String s_clientId;                 // Client ID (авто или из UI)
static String s_topicStatus;              // <base>/status
static String s_topicEvent;               // <base>/event
static String s_topicAvail;               // <base>/availability

static bool     s_inited    = false;      // mqttInit() уже вызван
static bool     s_online    = false;      // есть подтверждённое соединение
static uint32_t s_lastTryMs = 0;          // время последней попытки connect
static uint32_t s_retryMs   = MQ_RETRY_MIN_MS; // текущая пауза до повтора
static uint32_t s_lastStatMs = 0;         // время последней публикации статуса
static int8_t   s_prevState = -1;         // предыдущее состояние ИБП

//--------------------------------------------------------------
// Очередь событий (кольцевой буфер).
// Переполнение — теряем самое старое событие, счётчик потерь
// выводится в UART для диагностики.
//--------------------------------------------------------------
struct MqQueueItem {
    uint16_t bit;      // категория (0 — без категории)
    String   msg;      // текст события
};

static MqQueueItem s_q[MQ_QUEUE_SIZE];
static uint8_t     s_qHead   = 0;
static uint8_t     s_qTail   = 0;
static uint8_t     s_qCount  = 0;
static uint32_t    s_qDropped = 0;

//--------------------------------------------------------------
// Экранирование строки для JSON.
// Нужно для текста событий: кавычки, обратный слэш, переводы строк.
// Байты UTF-8 (> 0x7F) пропускаем как есть — JSON допускает UTF-8.
//--------------------------------------------------------------
static String mqJsonEscape(const String &s) {
    String out;
    out.reserve(s.length() + 8);

    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if ((uint8_t)c < 0x20) {
                    // Управляющие символы — в \u00XX
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04X", (unsigned)(uint8_t)c);
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

//--------------------------------------------------------------
// Нормализация базы топиков: убираем пробелы и хвостовые '/'.
// Пустая база заменяется дефолтом из config.h.
//--------------------------------------------------------------
static String mqNormalizeBase(const String &base) {
    String b = base;
    b.trim();
    while (b.endsWith("/")) {
        b.remove(b.length() - 1);
    }
    if (b.length() == 0) b = MQTT_TOPIC_BASE_DEFAULT;
    return b;
}

//--------------------------------------------------------------
// Client ID: из настроек, а если пусто — авто из MAC.
// Уникальный ID обязателен: два клиента с одинаковым ID
// брокер будет «выкидывать» друг друга.
//--------------------------------------------------------------
static String mqBuildClientId(const Config &cfg) {
    String id = cfg.mqClientId;
    id.trim();
    if (id.length() > 0) return id;

    uint64_t mac = ESP.getEfuseMac();
    char buf[48];
    snprintf(buf, sizeof(buf), "%s-%06X",
             FW_DEVICE_NAME, (unsigned)(mac & 0xFFFFFF));
    return String(buf);
}

//--------------------------------------------------------------
// Пересчёт имён топиков по базе
//--------------------------------------------------------------
static void mqBuildTopics(const Config &cfg) {
    String base   = mqNormalizeBase(cfg.mqBase);
    s_topicStatus = base + "/status";
    s_topicEvent  = base + "/event";
    s_topicAvail  = base + "/availability";
}

//--------------------------------------------------------------
// Имя категории события для JSON (латиницей — удобнее в автоматике)
//--------------------------------------------------------------
static const char *mqCatName(uint16_t bit) {
    switch (bit) {
        case MQ_EV_POWER: return "power";
        case MQ_EV_BATT:  return "battery";
        case MQ_EV_WOL:   return "wol";
        case MQ_EV_BOOT:  return "boot";
        case MQ_EV_WIFI:  return "wifi";
        case MQ_EV_SNMP:  return "snmp";
        case MQ_EV_NTP:   return "ntp";
        case MQ_EV_TEMP:  return "temp";
        default:          return "other";
    }
}

//--------------------------------------------------------------
// JSON полного состояния ИБП (тот же набор параметров, что и
// /api/status в дашборде, без секретов и без калибровки).
//--------------------------------------------------------------
static String mqBuildStatusJson() {
    UpsStatus st = upsGetStatus();

    String j;
    j.reserve(900);

    j  = "{";
    j += "\"fw\":\"" FW_RELEASE "\",";
    j += "\"ts\":\"" + mqJsonEscape(ntpDateTimeStr()) + "\",";
    j += "\"state\":\"" + String(upsStateName(st.state)) + "\",";
    j += "\"state_code\":" + String((int)st.state) + ",";
    j += "\"battery_v\":" + String(st.batteryVolts, 3) + ",";
    j += "\"input_v\":"   + String(st.inputVolts, 3) + ",";
    j += "\"input_present\":"    + String(st.inputPresent ? "true" : "false") + ",";
    j += "\"battery_low\":"      + String(st.batteryLow ? "true" : "false") + ",";
    j += "\"battery_critical\":" + String(st.batteryCritical ? "true" : "false") + ",";
    j += "\"battery_pct\":" + String(st.batteryPercent) + ",";
    j += "\"runtime_sec\":" + String((unsigned long)st.runtimeSec) + ",";
    j += "\"sec_on_batt\":" + String((unsigned long)st.secondsOnBattery) + ",";
    j += "\"power_losses\":" + String((unsigned long)upsGetPowerLossCount()) + ",";
    j += "\"uptime_sec\":" + String((unsigned long)sysUptimeSec()) + ",";
    j += "\"uptime_str\":\"" + mqJsonEscape(sysUptimeStr()) + "\",";
    j += "\"ntp_synced\":" + String(ntpIsSynced() ? "true" : "false") + ",";
    j += "\"temp_c\":" + String(g_lastTempC, 1) + ",";
    j += "\"heap_free\":" + String((unsigned long)ESP.getFreeHeap()) + ",";
    j += "\"ip\":\""   + mqJsonEscape(wifiGetIP())   + "\",";
    j += "\"ssid\":\"" + mqJsonEscape(wifiGetSSID()) + "\",";
    j += "\"rssi\":" + String((int)wifiGetRSSI()) + ",";
    j += "\"wifi_state\":\"" + String(wifiStateName(wifiGetState())) + "\",";
    j += "\"wol_status\":\"" + String(wolStatusCode()) + "\",";
    j += "\"tg_status\":\""  + String(telegramStatusCode()) + "\",";
    j += "\"em_status\":\""  + String(emailStatusCode()) + "\",";
    j += "\"log_total\":" + String((unsigned long)loggerTotalSize());
    j += "}";

    return j;
}

//--------------------------------------------------------------
// JSON события: категория, результат (ok/fail/none по тексту),
// сам текст и снимок ключевых параметров на момент события.
//--------------------------------------------------------------
static String mqBuildEventJson(uint16_t bit, const String &msg) {
    UpsStatus st = upsGetStatus();

    // Результат определяется по тексту события (как в TG/EM).
    EvtResult res = detectEvtResult(msg.c_str());
    const char *resStr = "none";
    if (res == EVT_RES_OK)   resStr = "ok";
    if (res == EVT_RES_FAIL) resStr = "fail";

    String j;
    j.reserve(340);

    j  = "{";
    j += "\"fw\":\"" FW_RELEASE "\",";
    j += "\"ts\":\"" + mqJsonEscape(ntpDateTimeStr()) + "\",";
    j += "\"uptime_sec\":" + String((unsigned long)sysUptimeSec()) + ",";
    j += "\"cat\":\"" + String(mqCatName(bit)) + "\",";
    j += "\"cat_bit\":" + String((unsigned)bit) + ",";
    j += "\"result\":\"" + String(resStr) + "\",";
    j += "\"text\":\"" + mqJsonEscape(msg) + "\",";
    j += "\"state\":\"" + String(upsStateName(st.state)) + "\",";
    j += "\"battery_v\":" + String(st.batteryVolts, 3) + ",";
    j += "\"input_v\":"   + String(st.inputVolts, 3) + ",";
    j += "\"battery_pct\":" + String(st.batteryPercent);
    j += "}";

    return j;
}

//--------------------------------------------------------------
// Публикация одного сообщения.
// Если не влезло в буфер или соединение оборвалось — пишем в UART.
//--------------------------------------------------------------
static bool mqPublish(const String &topic, const String &payload, bool retain) {
    if (s_mqtt == nullptr || !s_mqtt->connected()) return false;

    bool ok = s_mqtt->publish(topic.c_str(), payload.c_str(), retain);
    if (!ok) {
        DbgWarn("MQTT: publish failed (topic=%s, len=%u, buffer=%u)",
                topic.c_str(),
                (unsigned)payload.length(),
                (unsigned)MQ_BUFFER_SIZE);
    }
    return ok;
}

//--------------------------------------------------------------
// Подключение к брокеру.
// user/pass передаём только если логин задан (иначе — анонимно).
// LWT: retained "offline" в <base>/availability.
//--------------------------------------------------------------
static bool mqConnect() {
    if (!s_cfg.mqEnable) return false;
    if (s_cfg.mqHost.length() == 0) return false;

    // Таймаут TCP-connect (секунды) — чтобы не подвешивать loop().
    s_net->setTimeout(MQ_CONNECT_TIMEOUT_S);
    s_mqtt->setServer(s_cfg.mqHost.c_str(), s_cfg.mqPort);

    bool ok;
    if (s_cfg.mqUser.length() > 0) {
        ok = s_mqtt->connect(s_clientId.c_str(),
                             s_cfg.mqUser.c_str(),
                             s_cfg.mqPass.c_str(),
                             s_topicAvail.c_str(), 0, true, MQ_LWT_OFFLINE);
    } else {
        ok = s_mqtt->connect(s_clientId.c_str(), NULL, NULL,
                             s_topicAvail.c_str(), 0, true, MQ_LWT_OFFLINE);
    }

    if (!ok) {
        DbgWarn("MQTT: connect failed (state=%d) %s:%u",
                s_mqtt->state(),
                s_cfg.mqHost.c_str(),
                (unsigned)s_cfg.mqPort);
        return false;
    }

    s_online   = true;
    s_retryMs  = MQ_RETRY_MIN_MS;
    s_lastStatMs = millis();

    // Отмечаемся «на связи» и сразу отдаём актуальный статус,
    // чтобы подписчик не ждал ближайшего периода.
    mqPublish(s_topicAvail,  MQ_AVAIL_ONLINE, true);
    mqPublish(s_topicStatus, mqBuildStatusJson(), true);

    // Статус уже отправлен — запоминаем состояние, чтобы не
    // публиковать его повторно в этом же проходе mqttLoop().
    s_prevState = (int8_t)upsGetStatus().state;

    DbgInfo("MQTT: connected to %s:%u as '%s' (topics '%s/*')",
            s_cfg.mqHost.c_str(),
            (unsigned)s_cfg.mqPort,
            s_clientId.c_str(),
            mqNormalizeBase(s_cfg.mqBase).c_str());
    return true;
}

//--------------------------------------------------------------
// Инициализация модуля (setup)
//--------------------------------------------------------------
void mqttInit(const Config &cfg) {
    if (s_net == nullptr)  s_net  = new WiFiClient();
    if (s_mqtt == nullptr) s_mqtt = new PubSubClient(*s_net);

    // Буфер под статусный JSON и параметры keepalive.
    s_mqtt->setBufferSize(MQ_BUFFER_SIZE);
    s_mqtt->setKeepAlive(MQ_KEEPALIVE_S);
    s_mqtt->setSocketTimeout(MQ_SOCKET_TIMEOUT_S);

    s_inited = true;
    mqttSetConfig(cfg);

    // Первую попытку подключения делаем без 5-секундной паузы:
    // Wi-Fi к этому моменту уже подключён (setup ждёт до 15 с).
    s_lastTryMs = millis() - MQ_RETRY_MIN_MS;

    DbgInfo("MQTT: init, enabled=%s, broker=%s:%u, base='%s', period=%u s",
            cfg.mqEnable ? "yes" : "no",
            cfg.mqHost.length() ? cfg.mqHost.c_str() : "-",
            (unsigned)cfg.mqPort,
            mqNormalizeBase(cfg.mqBase).c_str(),
            (unsigned)cfg.mqPeriod);
}

//--------------------------------------------------------------
// Применение конфигурации (из web или при старте).
// Если брокер/учётка/топики изменились — переподключимся заново.
//--------------------------------------------------------------
void mqttSetConfig(const Config &cfg) {
    s_cfg      = cfg;
    s_clientId = mqBuildClientId(cfg);
    mqBuildTopics(cfg);

    // После смены настроек статус нужно опубликовать заново.
    s_prevState = -1;

    // Публикация выключена — очередь событий не копим.
    if (!cfg.mqEnable) {
        s_qHead  = 0;
        s_qTail  = 0;
        s_qCount = 0;
    }

    if (s_mqtt != nullptr && s_mqtt->connected()) {
        s_mqtt->disconnect();
    }
    s_online    = false;
    s_lastTryMs = 0;
    s_retryMs   = MQ_RETRY_MIN_MS;
}

//--------------------------------------------------------------
// Основной цикл
//--------------------------------------------------------------
void mqttLoop() {
    if (!s_inited) return;

    // 1. Публикация выключена или адрес не задан — связи не держим.
    if (!s_cfg.mqEnable || s_cfg.mqHost.length() == 0) {
        if (s_mqtt != nullptr && s_mqtt->connected()) {
            mqPublish(s_topicAvail, MQ_LWT_OFFLINE, true);
            s_mqtt->disconnect();
        }
        s_online = false;
        return;
    }

    // 2. Wi-Fi не подключён — брокер недоступен, ждём сеть.
    if (wifiGetState() != WIFI_ST_CONNECTED) {
        if (s_mqtt != nullptr && s_mqtt->connected()) {
            s_mqtt->disconnect();
        }
        s_online = false;
        return;
    }

    uint32_t now = millis();

    // 3. Нет связи — пробуем подключиться, но не чаще паузы.
    if (s_mqtt == nullptr || !s_mqtt->connected()) {
        s_online = false;
        if (now - s_lastTryMs < s_retryMs) return;
        s_lastTryMs = now;
        if (!mqConnect()) {
            // Нарастающая пауза: 5, 10, 20, 40, 60, 60... секунд.
            s_retryMs *= 2;
            if (s_retryMs > MQ_RETRY_MAX_MS) s_retryMs = MQ_RETRY_MAX_MS;
            return;
        }
    }

    // 4. Служебный цикл PubSubClient: keepalive (PINGREQ)
    //    и приём служебных пакетов. Подписки у нас нет.
    if (!s_mqtt->loop()) {
        s_online = false;
        return;
    }

    // R11.1: mqConnect() блокирующий (DNS + TCP + CONNACK), и внутри
    // он выставил s_lastStatMs уже ПОЗЖЕ значения now, взятого до
    // попытки подключения. Пересчитываем now, иначе разность
    // now - s_lastStatMs уходит в unsigned-переполнение и шаг 6
    // публикует статус второй раз сразу после коннекта.
    now = millis();

    // 5. Смена состояния ИБП — публикуем статус немедленно.
    UpsStatus st = upsGetStatus();
    if ((int8_t)st.state != s_prevState) {
        s_prevState  = (int8_t)st.state;
        s_lastStatMs = now;
        mqPublish(s_topicStatus, mqBuildStatusJson(), true);
    }

    // 6. Периодическая публикация статуса (0 — только по событию).
    if (s_cfg.mqPeriod > 0) {
        if (now - s_lastStatMs >= (uint32_t)s_cfg.mqPeriod * 1000UL) {
            s_lastStatMs = now;
            mqPublish(s_topicStatus, mqBuildStatusJson(), true);
        }
    }

    // 7. Отправка очереди событий: порциями, чтобы не задерживать loop().
    uint8_t n = 0;
    while (s_qCount > 0 && n < MQ_PUBLISH_PER_LOOP) {
        MqQueueItem &it = s_q[s_qHead];

        // Маска категорий: событие без категории (bit == 0)
        // публикуем всегда, остальные — по маске mqEvents.
        bool allowed = (it.bit == 0) || ((s_cfg.mqEvents & it.bit) != 0);
        if (allowed) {
            mqPublish(s_topicEvent, mqBuildEventJson(it.bit, it.msg), false);
        }

        s_qHead = (uint8_t)((s_qHead + 1) % MQ_QUEUE_SIZE);
        s_qCount--;
        n++;
    }
}

//--------------------------------------------------------------
// Постановка события в очередь (вызывается из логгера)
//--------------------------------------------------------------
void mqttNotify(uint16_t bit, const String &msg) {
    if (!s_inited) return;
    if (!s_cfg.mqEnable || s_cfg.mqHost.length() == 0) return;

    if (s_qCount >= MQ_QUEUE_SIZE) {
        // Очередь полна — жертвуем самым старым событием.
        s_qHead = (uint8_t)((s_qHead + 1) % MQ_QUEUE_SIZE);
        s_qCount--;
        s_qDropped++;
        DbgWarn("MQTT: queue overflow, dropped=%lu",
                (unsigned long)s_qDropped);
    }

    s_q[s_qTail].bit = bit;
    s_q[s_qTail].msg = msg;
    s_qTail = (uint8_t)((s_qTail + 1) % MQ_QUEUE_SIZE);
    s_qCount++;
}

//--------------------------------------------------------------
// Тест из дашборда: переподключиться и опубликовать статус + событие
//--------------------------------------------------------------
bool mqttSendTest() {
    if (!s_inited) return false;
    if (!s_cfg.mqEnable || s_cfg.mqHost.length() == 0) return false;

    // Тест всегда начинает с чистого соединения — так проверяются
    // именно те настройки, что сейчас введены в дашборде.
    // R11.2: перед отключением помечаем себя offline; DISCONNECT
    // чистый, LWT брокера не сработает, и без этого подписчик
    // увидел бы online без предшествующего offline.
    if (s_mqtt->connected()) {
        mqPublish(s_topicAvail, MQ_LWT_OFFLINE, true);
        s_mqtt->disconnect();
    }
    s_online = false;

    // mqConnect() сам публикует availability=online и status,
    // поэтому отдельная публикация статуса здесь не нужна
    // (R11.2: убран дубль status при нажатии кнопки теста).
    if (!mqConnect()) return false;

    return mqPublish(s_topicEvent,
                     mqBuildEventJson(0, String("MQTT test publish")),
                     false);
}

//--------------------------------------------------------------
// Геттеры состояния
//--------------------------------------------------------------
bool mqttIsConnected() {
    if (s_mqtt == nullptr) return false;
    return s_online && s_mqtt->connected();
}

uint32_t mqttQueueSize() {
    return (uint32_t)s_qCount;
}

String mqttStatusCode() {
    if (s_cfg.mqHost.length() == 0) return "NOTSET";
    if (!s_cfg.mqEnable)            return "OFF";
    if (!mqttIsConnected())         return "OFFLINE";
    if (s_qCount > 0)               return "QUEUE";
    return "ONLINE";
}

String mqttStatusText() {
    if (s_cfg.mqHost.length() == 0) return "Не настроен";
    if (!s_cfg.mqEnable)            return "Отключён";
    if (!mqttIsConnected())         return "Нет связи";
    if (s_qCount > 0) {
        return "Онлайн, очередь: " + String((unsigned)s_qCount);
    }
    return "Онлайн";
}
