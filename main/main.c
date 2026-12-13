#include "feeder_board_config.h"
#include "feeder_log.h"

#if FEEDER_OLED_TEST_ONLY
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "oled_ssd1306.h"

#define OLED_POWER_UP_DELAY_MS 200

void app_main(void)
{
    feeder_log_boot();
    vTaskDelay(pdMS_TO_TICKS(OLED_POWER_UP_DELAY_MS));

    static oled_ssd1306_t display;
    const oled_ssd1306_config_t config = {
        .i2c_port = FEEDER_OLED_I2C_PORT,
        .sda_gpio = FEEDER_OLED_SDA_GPIO,
        .scl_gpio = FEEDER_OLED_SCL_GPIO,
        .frequency_hz = FEEDER_OLED_I2C_FREQUENCY_HZ,
        .address = FEEDER_OLED_I2C_ADDRESS,
        .fallback_address = 0x3D,
    };

    FEEDER_LOGI(OLED, "I2C 测试 | SCL=GPIO%d | SDA=GPIO%d | %u Hz",
                (int)config.scl_gpio, (int)config.sda_gpio,
                (unsigned)config.frequency_hz);
    esp_err_t result = oled_ssd1306_init(&display, &config);
    if (result == ESP_OK) {
        result = oled_ssd1306_write_text(&display, 0, 0, "123");
    }
    if (result != ESP_OK) {
        FEEDER_LOGE(OLED, "显示测试失败 | %s", esp_err_to_name(result));
        return;
    }
    FEEDER_LOGI(OLED, "已发送显示内容 | 123");
}

#elif FEEDER_HX711_TEST_ONLY
#include "feeder_hx711_test.h"

void app_main(void)
{
    feeder_log_boot();
    feeder_hx711_test_run();
}

#elif FEEDER_PERIPHERALS_ONLY
#include "feeder_hardware.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void app_main(void)
{
    feeder_log_boot();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_err_t err = feeder_hardware_init();
    if (err != ESP_OK) {
        FEEDER_LOGW(HW, "部分外设初始化失败 | %s", esp_err_to_name(err));
    }
    err = feeder_hardware_start_test_task();
    if (err != ESP_OK) {
        FEEDER_LOGE(HW, "采样任务启动失败 | %s", esp_err_to_name(err));
    }
}

#else
#include <inttypes.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "feeder_hardware.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT BIT1
#define WIFI_MAXIMUM_RETRY 10
#define HTTP_RESPONSE_BUFFER_SIZE 8192
#define AI_REPLY_BUFFER_SIZE 513
#define AI_INPUT_MAX_LENGTH 256
#define AI_TEXT_BUFFER_SIZE 448
#define AI_WEIGHT_NOTE_SIZE 64
#define AI_FACTS_SIZE 104
#define AI_ID_MAX_LENGTH 32
#define DEEPSEEK_MAX_RETRIES 3
#define DEEPSEEK_RETRY_DELAY_MS 3000
#define FEED_ID_MAX_LENGTH 32
#define RECENT_FEED_COUNT 8
#define SCHEDULE_ENABLED_BIT 0x8000U
#define SCHEDULE_DEFAULT_MINUTE (8U * 60U)
#define SCHEDULE_POLL_MS 250
#define SCHEDULE_REPORT_RETRY_MS 15000
#define SCHEDULE_RECORD_LIMIT 14
#define SCHEDULE_RTC_OFFSET "+08:00"
#define IR_REPORT_POLL_MS 250
#define IR_REPORT_REFRESH_MS 60000
#define IR_SECONDS_BITS 17
#define IR_SECONDS_MASK ((1UL << IR_SECONDS_BITS) - 1)
#define IR_DAILY_SECONDS_MAX 86400
#define IR_VISIT_QUEUE_LIMIT 32
#define IR_VISIT_RETRY_MS 15000
#define WEIGHT_TEST_INTERVAL_MS 2000
#define WEIGHT_TEST_STEP_G 100
#define WEIGHT_TEST_MAX_G 1000
#define WEIGHT_REPORT_INTERVAL_MS 5000

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} http_response_buffer_t;

static EventGroupHandle_t wifi_event_group;
static SemaphoreHandle_t ai_task_gate;
static SemaphoreHandle_t feed_task_gate;
static char active_feed_id[FEED_ID_MAX_LENGTH + 1];
static struct {
    char id[FEED_ID_MAX_LENGTH + 1];
    bool ok;
} recent_feeds[RECENT_FEED_COUNT];
static size_t next_feed_slot;
static esp_mqtt_client_handle_t mqtt_client;
static atomic_bool mqtt_connected;
static atomic_uint mqtt_connection_count;
static atomic_uint saved_schedule = SCHEDULE_DEFAULT_MINUTE;
static atomic_ulong pending_schedule_post;
static atomic_ulong confirmed_schedule_post;
#if FEEDER_ENABLE_IR_SENSOR
static atomic_ulong pending_ir_post;
static atomic_ulong confirmed_ir_post;
#endif
static int wifi_retry_count;
static atomic_ulong message_id = 1;
static struct {
    char id[AI_ID_MAX_LENGTH + 1];
    char date[11];
    char prompt[640];
    char facts[AI_FACTS_SIZE];
} active_analysis;

static void copy_utf8_truncated(
    char *destination,
    size_t destination_size,
    const char *source
)
{
    if (destination_size == 0) {
        return;
    }

    size_t copy_length = strlen(source);
    if (copy_length >= destination_size) {
        copy_length = destination_size - 1;
        while (copy_length > 0 &&
               ((unsigned char)source[copy_length] & 0xC0) == 0x80) {
            copy_length--;
        }
    }

    memcpy(destination, source, copy_length);
    destination[copy_length] = '\0';
}

static bool topic_equals(
    const esp_mqtt_event_handle_t event,
    const char *expected_topic
)
{
    size_t expected_length = strlen(expected_topic);
    return event->topic_len == (int)expected_length &&
           strncmp(event->topic, expected_topic, expected_length) == 0;
}

static void publish_property_set_reply(
    const char *request_id,
    int code,
    const char *message
)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return;
    }

    char topic[208];
    char payload[256];

    snprintf(
        topic,
        sizeof(topic),
        "$sys/%s/%s/thing/property/set_reply",
        ONENET_PRODUCT_ID,
        ONENET_DEVICE_NAME
    );
    snprintf(
        payload,
        sizeof(payload),
        "{\"id\":\"%s\",\"code\":%d,\"msg\":\"%s\"}",
        request_id,
        code,
        message
    );

    esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 1, 0);
}

static void publish_ai_state(const char *reply, bool command_active)
{
    if (mqtt_client == NULL) {
        return;
    }

    char topic[192];
    snprintf(
        topic,
        sizeof(topic),
        "$sys/%s/%s/thing/property/post",
        ONENET_PRODUCT_ID,
        ONENET_DEVICE_NAME
    );

    cJSON *root = cJSON_CreateObject();
    cJSON *params = cJSON_CreateObject();
    cJSON *reply_property = cJSON_CreateObject();
    cJSON *command_property = cJSON_CreateObject();

    if (root == NULL || params == NULL || reply_property == NULL ||
        command_property == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(params);
        cJSON_Delete(reply_property);
        cJSON_Delete(command_property);
        FEEDER_LOGE(ONENET, "上报 AI 状态失败 | 无法创建消息");
        return;
    }

    char id_buffer[24];
    snprintf(id_buffer, sizeof(id_buffer), "%lu",
             atomic_fetch_add_explicit(&message_id, 1, memory_order_relaxed));
    cJSON_AddStringToObject(root, "id", id_buffer);
    cJSON_AddStringToObject(root, "version", "1.0");
    cJSON_AddStringToObject(reply_property, "value", reply);
    cJSON_AddBoolToObject(command_property, "value", command_active);
    cJSON_AddItemToObject(params, "ai_reply", reply_property);
    cJSON_AddItemToObject(params, "ai_cmd", command_property);
    cJSON_AddItemToObject(root, "params", params);

    char *payload = cJSON_PrintUnformatted(root);
    if (payload != NULL) {
        int result = esp_mqtt_client_enqueue(
            mqtt_client,
            topic,
            payload,
            0,
            1,
            0,
            true
        );
        if (result >= 0) {
            FEEDER_LOGI(ONENET, "上报 AI 状态 | msg_id=%d, 分析中=%d",
                        result, command_active);
        } else {
            FEEDER_LOGE(ONENET, "上报 AI 状态失败 | MQTT 错误=%d", result);
        }
        free(payload);
    }

    cJSON_Delete(root);
}

static esp_err_t http_event_handler(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) {
        return ESP_OK;
    }

    http_response_buffer_t *response = event->user_data;
    size_t available = response->capacity - response->length - 1;
    size_t copy_length = (size_t)event->data_len;
    if (copy_length > available) {
        copy_length = available;
    }

    if (copy_length > 0) {
        memcpy(
            response->data + response->length,
            event->data,
            copy_length
        );
        response->length += copy_length;
        response->data[response->length] = '\0';
    }

    return ESP_OK;
}

static char *create_deepseek_request(const char *prompt)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *messages = cJSON_CreateArray();
    cJSON *system_message = cJSON_CreateObject();
    cJSON *user_message = cJSON_CreateObject();

    if (root == NULL || messages == NULL || system_message == NULL ||
        user_message == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(messages);
        cJSON_Delete(system_message);
        cJSON_Delete(user_message);
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", DEEPSEEK_MODEL);
    cJSON_AddStringToObject(
        system_message,
        "role",
        "system"
    );
    cJSON_AddStringToObject(
        system_message,
        "content",
        "你是猫咪日常照护助手。像跟猫主人说话一样，用两句简短中文建议，不加标题。"
        "页面已经显示重量变化和停留次数，不要重复任何克数、秒数、次数或罗列重量变化原因。"
        "结合粮食变化和靠近食盆的行为，用‘下一餐可以看看…’指出一件值得主人亲眼核对的事。"
        "粮重减少可能来自进食、出粮、撒漏或人为取走，不能说成已经吃掉的克数。"
        "红外停留表示靠近食盆线索，不能确认是哪只宠物或一直在进食。"
        "只有提供昨天同一时段的数据才可说停留比昨天长或短，两者都不能单独说明食欲异常。"
        "停留变长但粮重变化小，可建议看看猫是否只是靠近或闻食；停留变短可建议观察下次是否实际吃了。"
        "有出粮动作失败可以先检查食盆和出粮口。若主人亲眼确认猫明显不吃或吃得明显少，提醒尽快联系兽医。"
        "不要诊断疾病、推荐药物、剂量或具体喂食量。缺少数据时说明还不能比较。"
    );
    cJSON_AddStringToObject(user_message, "role", "user");
    cJSON_AddStringToObject(user_message, "content", prompt);
    cJSON_AddItemToArray(messages, system_message);
    cJSON_AddItemToArray(messages, user_message);
    cJSON_AddItemToObject(root, "messages", messages);
    cJSON_AddNumberToObject(root, "temperature", 0.3);
    cJSON_AddNumberToObject(root, "max_tokens", 160);
    cJSON_AddBoolToObject(root, "stream", false);

    char *request_body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return request_body;
}

static esp_err_t call_deepseek(const char *prompt, char *reply, size_t reply_size)
{
    if (strcmp(DEEPSEEK_API_KEY, "YOUR_DEEPSEEK_API_KEY") == 0 ||
        strlen(DEEPSEEK_API_KEY) < 10) {
        copy_utf8_truncated(
            reply,
            reply_size,
            "DeepSeek API Key 尚未配置"
        );
        return ESP_ERR_INVALID_STATE;
    }

    char *request_body = create_deepseek_request(prompt);
    char *response_data = calloc(1, HTTP_RESPONSE_BUFFER_SIZE);
    if (request_body == NULL || response_data == NULL) {
        free(request_body);
        free(response_data);
        copy_utf8_truncated(reply, reply_size, "内存不足，AI 请求失败");
        return ESP_ERR_NO_MEM;
    }

    http_response_buffer_t response = {
        .data = response_data,
        .length = 0,
        .capacity = HTTP_RESPONSE_BUFFER_SIZE,
    };

    esp_http_client_config_t config = {
        .url = DEEPSEEK_API_URL,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        free(request_body);
        free(response_data);
        copy_utf8_truncated(reply, reply_size, "无法创建 HTTPS 客户端");
        return ESP_FAIL;
    }

    char authorization[192];
    snprintf(
        authorization,
        sizeof(authorization),
        "Bearer %s",
        DEEPSEEK_API_KEY
    );

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(
        client,
        "Content-Type",
        "application/json"
    );
    esp_http_client_set_header(client, "Authorization", authorization);
    esp_http_client_set_post_field(
        client,
        request_body,
        strlen(request_body)
    );

    FEEDER_LOGI(DEEPSEEK, "发送分析请求");
    esp_err_t result = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);

    if (result != ESP_OK) {
        snprintf(
            reply,
            reply_size,
            "DeepSeek 网络请求失败：%s",
            esp_err_to_name(result)
        );
    } else if (status_code != 200) {
        snprintf(
            reply,
            reply_size,
            "DeepSeek 返回 HTTP %d",
            status_code
        );
        result = ESP_FAIL;
    } else {
        cJSON *root = cJSON_Parse(response.data);
        cJSON *choices = cJSON_GetObjectItem(root, "choices");
        cJSON *first_choice = cJSON_GetArrayItem(choices, 0);
        cJSON *message = cJSON_GetObjectItem(first_choice, "message");
        cJSON *content = cJSON_GetObjectItem(message, "content");

        if (!cJSON_IsString(content) || content->valuestring == NULL) {
            copy_utf8_truncated(
                reply,
                reply_size,
                "DeepSeek 返回内容解析失败"
            );
            result = ESP_FAIL;
        } else {
            copy_utf8_truncated(reply, reply_size, content->valuestring);
            FEEDER_LOGI(DEEPSEEK, "收到分析结果");
        }
        cJSON_Delete(root);
    }

    esp_http_client_cleanup(client);
    free(request_body);
    free(response_data);
    return result;
}

static void publish_daily_analysis(const char *state, const char *text)
{
    char reply[AI_REPLY_BUFFER_SIZE];
    snprintf(reply, sizeof(reply), "%s|%s|%s|%s",
             active_analysis.id, active_analysis.date, state, text);
    publish_ai_state(reply, strcmp(state, "running") == 0);
}

static void deepseek_task(void *argument)
{
    (void)argument;
    char reply[AI_TEXT_BUFFER_SIZE - AI_FACTS_SIZE - 8] = "";
    esp_err_t result = ESP_FAIL;

    for (int attempt = 1; attempt <= DEEPSEEK_MAX_RETRIES; attempt++) {
        result = call_deepseek(active_analysis.prompt, reply, sizeof(reply));
        if (result == ESP_OK) {
            break;
        }

        FEEDER_LOGW(
            DEEPSEEK,
            "分析请求失败 | 第 %d/%d 次, %s",
            attempt,
            DEEPSEEK_MAX_RETRIES,
            esp_err_to_name(result)
        );
        if (attempt < DEEPSEEK_MAX_RETRIES) {
            vTaskDelay(pdMS_TO_TICKS(DEEPSEEK_RETRY_DELAY_MS));
        }
    }

    if (result == ESP_OK && reply[0] != '\0') {
        char analysis[AI_TEXT_BUFFER_SIZE];
        snprintf(analysis, sizeof(analysis), "@meal:%s\n%s", active_analysis.facts, reply);
        publish_daily_analysis("ok", analysis);
    } else {
        publish_daily_analysis("error", "AI 分析失败，请查看设备串口或稍后重试。");
    }
    xSemaphoreGive(ai_task_gate);
    vTaskDelete(NULL);
}

static void publish_feed_receipt(const char *feed_id, bool ok)
{
    const char topic[] = "$sys/" ONENET_PRODUCT_ID "/" ONENET_DEVICE_NAME
                         "/thing/property/post";
    char payload[224];
    unsigned long post_id = atomic_fetch_add_explicit(
        &message_id, 1, memory_order_relaxed
    );

    // The validated feed ID contains no characters that require JSON escaping.
    int length = snprintf(
        payload,
        sizeof(payload),
        "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":{\"aif_result\":{"
        "\"value\":\"{\\\"id\\\":\\\"%s\\\",\\\"ok\\\":%s,\\\"mode\\\":\\\"servo\\\"}\"}}}",
        post_id,
        feed_id,
        ok ? "true" : "false"
    );
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        esp_mqtt_client_enqueue(mqtt_client, topic, payload, length, 1, 0, true) < 0) {
        FEEDER_LOGE(FEED, "出粮回执上报失败 | id=%s", feed_id);
    }
}

static void feed_task(void *argument)
{
    (void)argument;
    bool ok = feeder_hardware_dispense_once() == ESP_OK;
    memcpy(recent_feeds[next_feed_slot].id, active_feed_id,
           sizeof(active_feed_id));
    recent_feeds[next_feed_slot].ok = ok;
    next_feed_slot = (next_feed_slot + 1) % RECENT_FEED_COUNT;
    publish_feed_receipt(active_feed_id, ok);
    xSemaphoreGive(feed_task_gate);
    vTaskDelete(NULL);
}

static void handle_feed_command(const char *request_id, cJSON *command)
{
    if (cJSON_IsObject(command)) {
        command = cJSON_GetObjectItemCaseSensitive(command, "value");
    }
    const char *feed_id = cJSON_GetStringValue(command);
    const char id_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t length = feed_id == NULL ? 0 : strlen(feed_id);
    if (length == 0 || length > FEED_ID_MAX_LENGTH ||
        strspn(feed_id, id_chars) != length) {
        FEEDER_LOGW(FEED, "拒绝立即出粮指令 | 请求 ID 无效");
        publish_property_set_reply(request_id, 400, "invalid feed id");
        return;
    }

    if (feed_task_gate == NULL) {
        publish_property_set_reply(request_id, 503, "feed unavailable");
        return;
    }
    if (xSemaphoreTake(feed_task_gate, 0) != pdTRUE) {
        publish_property_set_reply(request_id, 409, "feed busy");
        return;
    }

    for (size_t i = 0; i < RECENT_FEED_COUNT; i++) {
        if (strcmp(recent_feeds[i].id, feed_id) == 0) {
            publish_property_set_reply(request_id, 200, "feed already processed");
            publish_feed_receipt(feed_id, recent_feeds[i].ok);
            xSemaphoreGive(feed_task_gate);
            return;
        }
    }

    memcpy(active_feed_id, feed_id, length + 1);
    FEEDER_LOGI(FEED, "收到立即出粮指令 | id=%s", feed_id);
    if (xTaskCreate(feed_task, "feed_task", 4096, NULL, 4, NULL) != pdPASS) {
        xSemaphoreGive(feed_task_gate);
        publish_property_set_reply(request_id, 500, "feed task failed");
        return;
    }
    publish_property_set_reply(request_id, 200, "feed accepted");
}

static bool enqueue_feeder_properties(const char *params, unsigned long post_id)
{
    const char topic[] = "$sys/" ONENET_PRODUCT_ID "/" ONENET_DEVICE_NAME
                         "/thing/property/post";
    char payload[200];
    int length = snprintf(payload, sizeof(payload),
                          "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":%s}",
                          post_id, params);
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        esp_mqtt_client_enqueue(mqtt_client, topic, payload, length, 1, 0, false) < 0) {
        FEEDER_LOGW(ONENET, "喂食器属性上报入队失败");
        return false;
    }
    return true;
}

static bool publish_feeder_properties(const char *params)
{
    unsigned long post_id = atomic_fetch_add_explicit(&message_id, 1, memory_order_relaxed);
    return enqueue_feeder_properties(params, post_id);
}

static uint32_t rtc_day_key(const ds1302_datetime_t *time)
{
    return (2000U + time->year) * 10000U + time->month * 100U + time->day;
}

#if FEEDER_ENABLE_IR_SENSOR
typedef struct {
    uint32_t id;
    feeder_ir_visit_t visit;
} ir_visit_record_t;

typedef struct {
    uint32_t size;
    ir_visit_record_t records[IR_VISIT_QUEUE_LIMIT];
} ir_visit_outbox_t;

static bool save_ir_outbox(nvs_handle_t storage, const ir_visit_outbox_t *outbox)
{
    if (storage == 0) {
        return true;
    }
    esp_err_t err = nvs_set_blob(storage, "ir_visits", outbox, sizeof(*outbox));
    if (err == ESP_OK) {
        err = nvs_commit(storage);
    }
    if (err != ESP_OK) {
        FEEDER_LOGW(IR, "保存停留明细失败 | %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void publish_ir_visit(const ir_visit_record_t *record)
{
    const ds1302_datetime_t *time = &record->visit.ended_at;
    char params[148];
    snprintf(params, sizeof(params),
             "{\"aif_ir_event\":{\"value\":\"{\\\"id\\\":\\\"ir-%08" PRIx32 "\\\","
             "\\\"at\\\":\\\"%04u-%02u-%02uT%02u:%02u:%02u" SCHEDULE_RTC_OFFSET
             "\\\",\\\"ms\\\":%" PRIu32 "}\"}}",
             record->id, 2000U + time->year, (unsigned)time->month,
             (unsigned)time->day, (unsigned)time->hour, (unsigned)time->minute,
             (unsigned)time->second, record->visit.duration_ms);
    unsigned long post_id = atomic_fetch_add_explicit(&message_id, 1, memory_order_relaxed);
    atomic_store(&pending_ir_post, post_id);
    if (!enqueue_feeder_properties(params, post_id)) {
        atomic_store(&pending_ir_post, 0);
    }
}

static void process_ir_visits(ir_visit_outbox_t *outbox, nvs_handle_t storage,
                              TickType_t now, TickType_t *last_attempt)
{
    feeder_ir_visit_t visit;
    while (feeder_hardware_take_ir_visit(&visit)) {
        if (outbox->size >= IR_VISIT_QUEUE_LIMIT) {
            FEEDER_LOGW(IR, "停留明细待上报空间已满");
            continue;
        }
        uint32_t id = esp_random();
        outbox->records[outbox->size++] = (ir_visit_record_t) {
            .id = id, .visit = visit,
        };
        if (storage == 0) {
            FEEDER_LOGW(IR, "停留记录暂存于内存 | ir-%08" PRIx32, id);
        } else if (save_ir_outbox(storage, outbox)) {
            FEEDER_LOGI(IR, "停留记录已保存 | ir-%08" PRIx32, id);
        }
    }
    unsigned long pending = atomic_load(&pending_ir_post);
    if (outbox->size && pending && atomic_load(&confirmed_ir_post) == pending) {
        ir_visit_outbox_t remaining = {0};
        remaining.size = outbox->size - 1;
        memcpy(remaining.records, outbox->records + 1,
               remaining.size * sizeof(remaining.records[0]));
        if (save_ir_outbox(storage, &remaining)) {
            FEEDER_LOGI(IR, "OneNET 已确认停留记录 | ir-%08" PRIx32,
                        outbox->records[0].id);
            *outbox = remaining;
            atomic_store(&pending_ir_post, 0);
            *last_attempt = 0;
        } else {
            return;
        }
    }
    if (outbox->size && mqtt_connected &&
        (*last_attempt == 0 || now - *last_attempt >= pdMS_TO_TICKS(IR_VISIT_RETRY_MS))) {
        *last_attempt = now;
        publish_ir_visit(&outbox->records[0]);
    } else if (outbox->size == 0) {
        *last_attempt = 0;
    }
}

static void infrared_report_task(void *argument)
{
    (void)argument;
    nvs_handle_t storage = 0;
    bool storage_ready = nvs_open("feeder", NVS_READWRITE, &storage) == ESP_OK;
    uint64_t stored = 0;
    if (storage_ready) {
        esp_err_t err = nvs_get_u64(storage, "ir_metrics", &stored);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            uint64_t legacy = 0;
            if (nvs_get_u64(storage, "ir_daily", &legacy) == ESP_OK) {
                stored = ((legacy >> 32) << 33) |
                         ((uint64_t)((uint32_t)legacy & UINT16_MAX) << IR_SECONDS_BITS);
            }
        }
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
            FEEDER_LOGW(IR, "读取已保存的红外次数失败 | %s", esp_err_to_name(err));
        }
    } else {
        FEEDER_LOGW(IR, "无法打开红外计数存储");
    }
    uint32_t day = stored >> 33;
    uint32_t count = (stored >> IR_SECONDS_BITS) & UINT16_MAX;
    uint32_t seconds = stored & IR_SECONDS_MASK;
    uint32_t previous_raw = 0;
    uint64_t previous_seconds = 0;
    unsigned reported_connection = 0;
    uint64_t reported = UINT64_MAX;
    TickType_t last_report = 0;
    TickType_t last_visit_attempt = 0;
    ir_visit_outbox_t visits = {0};
    size_t visit_size = sizeof(visits);
    if (storage_ready &&
        (nvs_get_blob(storage, "ir_visits", &visits, &visit_size) != ESP_OK ||
         visit_size != sizeof(visits) || visits.size > IR_VISIT_QUEUE_LIMIT)) {
        memset(&visits, 0, sizeof(visits));
    }

    while (true) {
        process_ir_visits(&visits, storage_ready ? storage : 0,
                          xTaskGetTickCount(), &last_visit_attempt);
        feeder_hardware_snapshot_t snapshot;
        if (feeder_hardware_get_snapshot(&snapshot) == ESP_OK && snapshot.rtc_valid) {
            uint32_t today = rtc_day_key(&snapshot.time);
            uint32_t delta = snapshot.feeding_event_count - previous_raw;
            previous_raw = snapshot.feeding_event_count;
            uint64_t completed = snapshot.infrared_completed_us / 1000000ULL;
            uint64_t dwell_delta = completed - previous_seconds;
            previous_seconds = completed;
            if (today != day) {
                day = today;
                count = 0;
                seconds = 0;
            }
            count += delta > UINT16_MAX - count ? UINT16_MAX - count : delta;
            seconds += dwell_delta > IR_DAILY_SECONDS_MAX - seconds
                ? IR_DAILY_SECONDS_MAX - seconds : (uint32_t)dwell_delta;

            // Store the day with both cumulative values in one NVS entry.
            uint64_t daily = ((uint64_t)day << 33) |
                             ((uint64_t)count << IR_SECONDS_BITS) | seconds;
            if (daily != stored) {
                stored = daily;
                if (storage_ready) {
                    esp_err_t err = nvs_set_u64(storage, "ir_metrics", daily);
                    if (err == ESP_OK) {
                        err = nvs_commit(storage);
                    }
                    if (err != ESP_OK) {
                        FEEDER_LOGW(IR, "保存红外次数失败 | %s", esp_err_to_name(err));
                    }
                }
            }

            unsigned connection = atomic_load(&mqtt_connection_count);
            TickType_t now = xTaskGetTickCount();
            if (mqtt_connected && (daily != reported || connection != reported_connection ||
                now - last_report >= pdMS_TO_TICKS(IR_REPORT_REFRESH_MS))) {
                char params[48];
                snprintf(params, sizeof(params), "{\"aif_count\":{\"value\":%" PRIu32 "}}", count);
                bool count_sent = publish_feeder_properties(params);
                snprintf(params, sizeof(params), "{\"aif_ir_seconds\":{\"value\":%" PRIu32 "}}", seconds);
                bool duration_sent = publish_feeder_properties(params);
                if (count_sent && duration_sent) {
                    reported = daily;
                    reported_connection = connection;
                    last_report = now;
                    FEEDER_LOGI(IR, "上报今日红外次数 | %" PRIu32, count);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(IR_REPORT_POLL_MS));
    }
}
#endif

static void publish_schedule(void)
{
    unsigned minute = saved_schedule & ~SCHEDULE_ENABLED_BIT;
    char params[96];
    snprintf(params, sizeof(params),
             "{\"aif_time\":{\"value\":\"%02u:%02u\"},\"aif_timer\":{\"value\":%s}}",
             minute / 60, minute % 60,
             (saved_schedule & SCHEDULE_ENABLED_BIT) ? "true" : "false");
    publish_feeder_properties(params);
}

static const cJSON *schedule_value(const cJSON *property)
{
    return cJSON_IsObject(property)
        ? cJSON_GetObjectItemCaseSensitive(property, "value") : property;
}

static bool parse_schedule_time(const char *time, unsigned *minute)
{
    if (time == NULL || strlen(time) != 5 || time[2] != ':' ||
        strspn(time, "0123456789") != 2 ||
        strspn(time + 3, "0123456789") != 2) {
        return false;
    }
    unsigned hours = (time[0] - '0') * 10 + time[1] - '0';
    unsigned minutes = (time[3] - '0') * 10 + time[4] - '0';
    if (hours > 23 || minutes > 59) {
        return false;
    }
    *minute = hours * 60 + minutes;
    return true;
}

static void handle_schedule_set(const char *request_id, const cJSON *time,
                                const cJSON *timer)
{
    unsigned minute = saved_schedule & ~SCHEDULE_ENABLED_BIT;
    const cJSON *enabled = schedule_value(timer);
    if ((time != NULL &&
         !parse_schedule_time(cJSON_GetStringValue(schedule_value(time)), &minute)) ||
        (timer != NULL && !cJSON_IsBool(enabled))) {
        publish_property_set_reply(request_id, 400, "invalid schedule");
        return;
    }
    bool is_enabled = timer == NULL
        ? (saved_schedule & SCHEDULE_ENABLED_BIT) != 0 : cJSON_IsTrue(enabled);
    uint16_t schedule = minute | (is_enabled ? SCHEDULE_ENABLED_BIT : 0);
    nvs_handle_t storage;
    esp_err_t err = nvs_open("feeder", NVS_READWRITE, &storage);
    if (err == ESP_OK) {
        err = nvs_set_u16(storage, "schedule", schedule);
        if (err == ESP_OK) {
            err = nvs_commit(storage);
        }
        nvs_close(storage);
    }
    if (err != ESP_OK) {
        FEEDER_LOGE(FEED, "保存计划失败 | %s", esp_err_to_name(err));
        publish_property_set_reply(request_id, 500, "schedule save failed");
        return;
    }
    saved_schedule = schedule;
    FEEDER_LOGI(FEED, "计划已保存 | %02u:%02u | 启用=%d",
                minute / 60, minute % 60, is_enabled);
    publish_property_set_reply(request_id, 200, "schedule saved");
    publish_schedule();
}

static void load_schedule(void)
{
    nvs_handle_t storage;
    if (nvs_open("feeder", NVS_READONLY, &storage) == ESP_OK) {
        uint16_t stored;
        if (nvs_get_u16(storage, "schedule", &stored) == ESP_OK &&
            (stored & ~SCHEDULE_ENABLED_BIT) < 24 * 60) {
            saved_schedule = stored;
        }
        nvs_close(storage);
    }
}

static esp_err_t claim_scheduled_feed(uint64_t slot, bool *claimed)
{
    *claimed = false;
    nvs_handle_t storage;
    esp_err_t err = nvs_open("feeder", NVS_READWRITE, &storage);
    if (err != ESP_OK) {
        return err;
    }

    uint64_t last_slot = 0;
    err = nvs_get_u64(storage, "last_auto_slot", &last_slot);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK && last_slot < slot) {
        // Persist the claim before moving the servo so a reset cannot replay it.
        err = nvs_set_u64(storage, "last_auto_slot", slot);
        if (err == ESP_OK) {
            err = nvs_commit(storage);
        }
        *claimed = err == ESP_OK;
    }
    nvs_close(storage);
    return err;
}

typedef struct {
    uint32_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t ok;
} scheduled_feed_record_t;

typedef struct {
    uint32_t count;
    scheduled_feed_record_t records[SCHEDULE_RECORD_LIMIT];
} scheduled_feed_history_t;

static esp_err_t store_scheduled_history(const scheduled_feed_history_t *history)
{
    nvs_handle_t storage;
    esp_err_t err = nvs_open("feeder", NVS_READWRITE, &storage);
    if (err == ESP_OK) {
        err = nvs_set_blob(storage, "auto_history", history, sizeof(*history));
        if (err == ESP_OK) {
            err = nvs_commit(storage);
        }
        nvs_close(storage);
    }
    return err;
}

static void load_scheduled_history(scheduled_feed_history_t *history)
{
    nvs_handle_t storage;
    if (nvs_open("feeder", NVS_READONLY, &storage) != ESP_OK) {
        return;
    }
    size_t size = sizeof(*history);
    esp_err_t err = nvs_get_blob(storage, "auto_history", history, &size);
    nvs_close(storage);
    if (err != ESP_OK || size != sizeof(*history) ||
        history->count > SCHEDULE_RECORD_LIMIT) {
        memset(history, 0, sizeof(*history));
    }
}

static void record_scheduled_feed(scheduled_feed_history_t *history,
                                  const ds1302_datetime_t *time, bool ok)
{
    if (history->count == SCHEDULE_RECORD_LIMIT) {
        FEEDER_LOGE(FEED, "定时出粮待上报记录已满");
        return;
    }
    history->records[history->count++] = (scheduled_feed_record_t) {
        .day = rtc_day_key(time), .hour = time->hour, .minute = time->minute,
        .second = time->second, .ok = ok,
    };
    esp_err_t err = store_scheduled_history(history);
    if (err != ESP_OK) {
        FEEDER_LOGE(FEED, "保存定时出粮结果失败 | %s", esp_err_to_name(err));
    }
}

static void publish_scheduled_record(const scheduled_feed_record_t *record)
{
    const char topic[] = "$sys/" ONENET_PRODUCT_ID "/" ONENET_DEVICE_NAME
                         "/thing/property/post";
    unsigned long post_id = atomic_fetch_add_explicit(
        &message_id, 1, memory_order_relaxed);
    unsigned day = record->day;
    char payload[256];
    int length = snprintf(payload, sizeof(payload),
        "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":{\"aif_result\":{"
        "\"value\":\"{\\\"id\\\":\\\"timer-%08u-%02u%02u\\\",\\\"ok\\\":%s,"
        "\\\"mode\\\":\\\"servo\\\",\\\"source\\\":\\\"timer\\\","
        "\\\"at\\\":\\\"%04u-%02u-%02uT%02u:%02u:%02u" SCHEDULE_RTC_OFFSET "\\\"}\"}}}",
        post_id, day, (unsigned)record->hour, (unsigned)record->minute,
        record->ok ? "true" : "false",
        day / 10000, day / 100 % 100, day % 100,
        (unsigned)record->hour, (unsigned)record->minute, (unsigned)record->second);
    atomic_store(&pending_schedule_post, post_id);
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        esp_mqtt_client_enqueue(mqtt_client, topic, payload, length, 1, 0, false) < 0) {
        atomic_store(&pending_schedule_post, 0);
        FEEDER_LOGW(FEED, "定时出粮记录上报入队失败");
    }
}

static void consume_property_post_reply(const char *data, int length)
{
    cJSON *root = cJSON_ParseWithLength(data, length);
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "id"));
    if (id != NULL && id[0] != '\0' && strlen(id) <= 10 &&
        strspn(id, "0123456789") == strlen(id) &&
        cJSON_IsNumber(code)) {
        unsigned long confirmed = strtoul(id, NULL, 10);
        if (confirmed && code->valueint == 200 && confirmed == atomic_load(&pending_schedule_post)) {
            atomic_store(&confirmed_schedule_post, confirmed);
        }
#if FEEDER_ENABLE_IR_SENSOR
        if (confirmed && confirmed == atomic_load(&pending_ir_post)) {
            if (code->valueint == 200) {
                atomic_store(&confirmed_ir_post, confirmed);
            } else {
                const char *message = cJSON_GetStringValue(
                    cJSON_GetObjectItemCaseSensitive(root, "msg"));
                FEEDER_LOGW(IR, "OneNET 未接收停留记录 | code=%d | %s",
                            code->valueint, message != NULL ? message : "");
            }
        }
#endif
    }
    cJSON_Delete(root);
}

static void scheduled_feed_task(void *argument)
{
    (void)argument;
    uint64_t checked_slot = 0;
    scheduled_feed_history_t history = {0};
    load_scheduled_history(&history);
    bool attempted_report = false;
    TickType_t last_report = 0;
    while (true) {
        feeder_hardware_snapshot_t snapshot;
        unsigned schedule = atomic_load(&saved_schedule);
        if ((schedule & SCHEDULE_ENABLED_BIT) &&
            feeder_hardware_get_snapshot(&snapshot) == ESP_OK &&
            snapshot.rtc_valid &&
            snapshot.time.hour * 60U + snapshot.time.minute ==
                (schedule & ~SCHEDULE_ENABLED_BIT)) {
            const ds1302_datetime_t *time = &snapshot.time;
            uint32_t day = rtc_day_key(time);
            uint64_t slot = (uint64_t)day * (24U * 60U) +
                            time->hour * 60U + time->minute;
            if (slot > checked_slot &&
                xSemaphoreTake(feed_task_gate, 0) == pdTRUE) {
                if (schedule == atomic_load(&saved_schedule)) {
                    checked_slot = slot;
                    bool claimed;
                    esp_err_t err = claim_scheduled_feed(slot, &claimed);
                    if (err != ESP_OK) {
                        FEEDER_LOGE(FEED, "定时出粮未执行 | 无法保存执行记录 | %s",
                                    esp_err_to_name(err));
                    } else if (claimed) {
                        FEEDER_LOGI(FEED, "触发定时出粮 | %lu %02u:%02u",
                                    (unsigned long)day, (unsigned)time->hour,
                                    (unsigned)time->minute);
                        bool ok = feeder_hardware_dispense_once() == ESP_OK;
                        record_scheduled_feed(&history, time, ok);
                    }
                }
                xSemaphoreGive(feed_task_gate);
            }
        }
        unsigned long pending = atomic_load(&pending_schedule_post);
        if (history.count > 0 && pending != 0 &&
            atomic_load(&confirmed_schedule_post) == pending) {
            scheduled_feed_history_t remaining = {0};
            remaining.count = history.count - 1;
            memcpy(remaining.records, history.records + 1,
                   remaining.count * sizeof(remaining.records[0]));
            esp_err_t err = store_scheduled_history(&remaining);
            if (err == ESP_OK) {
                FEEDER_LOGI(FEED, "OneNET 已确认定时出粮记录 | timer-%08u-%02u%02u",
                            (unsigned)history.records[0].day,
                            (unsigned)history.records[0].hour,
                            (unsigned)history.records[0].minute);
                history = remaining;
                attempted_report = false;
            } else {
                FEEDER_LOGW(FEED, "更新待上报记录失败 | %s", esp_err_to_name(err));
            }
            atomic_store(&pending_schedule_post, 0);
        }
        TickType_t now = xTaskGetTickCount();
        if (history.count > 0 && mqtt_connected && (!attempted_report ||
            now - last_report >= pdMS_TO_TICKS(SCHEDULE_REPORT_RETRY_MS))) {
            attempted_report = true;
            last_report = now;
            publish_scheduled_record(&history.records[0]);
        }
        vTaskDelay(pdMS_TO_TICKS(SCHEDULE_POLL_MS));
    }
}

static bool valid_analysis_count(const cJSON *value)
{
    return cJSON_IsNumber(value) && value->valueint >= 0 &&
           value->valueint <= 1000000 && value->valuedouble == value->valueint;
}

static double read_analysis_weight(const cJSON *value)
{
    return cJSON_IsNumber(value) && value->valuedouble >= 0 &&
           value->valuedouble <= 1000000 ? value->valuedouble : -1.0;
}

static int read_analysis_seconds(const cJSON *value)
{
    return valid_analysis_count(value) && value->valueint <= IR_DAILY_SECONDS_MAX
        ? value->valueint : -1;
}

static bool read_analysis_totals(const cJSON *value, int totals[2])
{
    if (!cJSON_IsArray(value) || cJSON_GetArraySize(value) != 2) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        const cJSON *count = cJSON_GetArrayItem(value, i);
        if (!valid_analysis_count(count)) {
            return false;
        }
        totals[i] = count->valueint;
    }
    return true;
}

static void handle_daily_analysis(const char *request_id, const cJSON *property)
{
    const char *data = cJSON_GetStringValue(schedule_value(property));
    if (data == NULL || strlen(data) > AI_INPUT_MAX_LENGTH) {
        publish_property_set_reply(request_id, 400, "invalid report");
        return;
    }

    cJSON *root = cJSON_ParseWithOpts(data, NULL, true);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "id"));
    const char *date = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "date"));
    const cJSON *ir = cJSON_GetObjectItemCaseSensitive(root, "ir");
    int manual[2], timer[2];
    const char digits[] = "0123456789";
    if (id == NULL || strlen(id) > AI_ID_MAX_LENGTH ||
        strncmp(id, "ai-", 3) != 0 || id[3] == '\0' ||
        strspn(id, "0123456789abcdefghijklmnopqrstuvwxyz-") != strlen(id) ||
        date == NULL || strlen(date) != 10 || date[4] != '-' || date[7] != '-' ||
        strspn(date, digits) != 4 || strspn(date + 5, digits) != 2 ||
        strspn(date + 8, digits) != 2 ||
        !read_analysis_totals(cJSON_GetObjectItemCaseSensitive(root, "m"), manual) ||
        !read_analysis_totals(cJSON_GetObjectItemCaseSensitive(root, "t"), timer) ||
        (!cJSON_IsNull(ir) && !valid_analysis_count(ir))) {
        cJSON_Delete(root);
        publish_property_set_reply(request_id, 400, "invalid report");
        return;
    }

    if (xSemaphoreTake(ai_task_gate, 0) != pdTRUE) {
        cJSON_Delete(root);
        publish_property_set_reply(request_id, 409, "analysis busy");
        return;
    }

    strlcpy(active_analysis.id, id, sizeof(active_analysis.id));
    strlcpy(active_analysis.date, date, sizeof(active_analysis.date));
    char infrared[32] = "暂无读数";
    if (cJSON_IsNumber(ir)) {
        snprintf(infrared, sizeof(infrared), "%d 次", ir->valueint);
    }
    const cJSON *last = cJSON_GetObjectItemCaseSensitive(root, "last");
    const char *last_time = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(last, "time"));
    const cJSON *last_timer = cJSON_GetObjectItemCaseSensitive(last, "timer");
    const cJSON *last_ok = cJSON_GetObjectItemCaseSensitive(last, "ok");
    char latest[80] = "今日暂无出粮回执";
    unsigned minute;
    if (parse_schedule_time(last_time, &minute) &&
        cJSON_IsBool(last_timer) && cJSON_IsBool(last_ok)) {
        snprintf(latest, sizeof(latest), "%02u:%02u %s%s", minute / 60, minute % 60,
                 cJSON_IsTrue(last_timer) ? "定时出粮" : "手动出粮",
                 cJSON_IsTrue(last_ok) ? "动作完成" : "动作失败");
    }
    double end_g = read_analysis_weight(cJSON_GetObjectItemCaseSensitive(root, "weight_g"));
    double start_g = read_analysis_weight(cJSON_GetObjectItemCaseSensitive(root, "base_g"));
    const char *from = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "from"));
    const char *to = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "to"));
    unsigned from_minute, to_minute;
    bool has_window = start_g >= 0 && end_g >= 0 &&
                      parse_schedule_time(from, &from_minute) &&
                      parse_schedule_time(to, &to_minute) && from_minute <= to_minute;
    int dwell = read_analysis_seconds(cJSON_GetObjectItemCaseSensitive(root, "ir_s"));
    int yesterday = read_analysis_seconds(cJSON_GetObjectItemCaseSensitive(root, "prev_s"));
    int visits = cJSON_IsNumber(ir) ? ir->valueint : -1;
    char weight_note[128] = "今日称重记录不足，无法比较粮重变化。";
    if (has_window) {
        snprintf(weight_note, sizeof(weight_note),
                 "%s 至 %s，粮重从 %.1f 克变为 %.1f 克，后减前 %.1f 克。",
                 from, to, start_g, end_g, end_g - start_g);
    } else if (end_g >= 0) {
        snprintf(weight_note, sizeof(weight_note), "当前余粮 %.1f 克，无法比较今日变化。", end_g);
    }
    char duration_note[140] = "今日停留时长暂无记录。";
    if (dwell >= 0 && yesterday >= 0) {
        snprintf(duration_note, sizeof(duration_note),
                 "今日累计停留 %d 秒，昨天同一时段 %d 秒。", dwell, yesterday);
    } else if (dwell >= 0) {
        snprintf(duration_note, sizeof(duration_note),
                 "今日累计停留 %d 秒，昨天同一时段暂无可比记录。", dwell);
    }
    snprintf(active_analysis.facts, sizeof(active_analysis.facts),
             "%.1f,%.1f,%s,%s,%d,%d,%d",
             has_window ? start_g : -1.0, end_g,
             has_window ? from : "-", has_window ? to : "-", visits, dwell, yesterday);
    snprintf(active_analysis.prompt, sizeof(active_analysis.prompt),
             "日期 %s。手动出粮动作完成 %d 次，失败 %d 次。"
             "定时出粮动作完成 %d 次，失败 %d 次。红外检测 %s。最近出粮记录 %s。"
             "%s%s",
             active_analysis.date, manual[0], manual[1], timer[0], timer[1],
             infrared, latest, weight_note, duration_note);
    cJSON_Delete(root);

    publish_daily_analysis("running", "");
    if (xTaskCreate(deepseek_task, "deepseek_task", 12288, NULL, 5, NULL) != pdPASS) {
        publish_daily_analysis("error", "无法启动 AI 分析任务。");
        xSemaphoreGive(ai_task_gate);
        publish_property_set_reply(request_id, 500, "analysis task failed");
    } else {
        publish_property_set_reply(request_id, 200, "analysis accepted");
    }
}

static void handle_property_set(
    const char *data,
    size_t data_length
)
{
    cJSON *root = cJSON_ParseWithLength(data, data_length);
    if (root == NULL) {
        FEEDER_LOGE(ONENET, "解析属性指令失败 | JSON 无效");
        return;
    }

    char request_id[32] = "0";
    cJSON *id = cJSON_GetObjectItem(root, "id");
    if (cJSON_IsString(id) && id->valuestring != NULL) {
        strlcpy(request_id, id->valuestring, sizeof(request_id));
    } else if (cJSON_IsNumber(id)) {
        snprintf(request_id, sizeof(request_id), "%.0f", id->valuedouble);
    }

    cJSON *params = cJSON_GetObjectItem(root, "params");
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(params, "aif_time");
    const cJSON *timer = cJSON_GetObjectItemCaseSensitive(params, "aif_timer");
    if (time != NULL || timer != NULL) {
        handle_schedule_set(request_id, time, timer);
        cJSON_Delete(root);
        return;
    }
    cJSON *feed = cJSON_GetObjectItemCaseSensitive(params, "aif_feed");
    if (feed != NULL) {
        handle_feed_command(request_id, feed);
        cJSON_Delete(root);
        return;
    }

    const cJSON *analysis = cJSON_GetObjectItemCaseSensitive(params, "aif_ai_input");
    if (analysis != NULL) {
        handle_daily_analysis(request_id, analysis);
    } else {
        publish_property_set_reply(request_id, 400, "unsupported property");
    }
    cJSON_Delete(root);
}

static void wifi_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data
)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        FEEDER_LOGI(WIFI, "开始连接");
        esp_wifi_connect();
        return;
    }

    if (event_base == WIFI_EVENT &&
        event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (wifi_retry_count < WIFI_MAXIMUM_RETRY) {
            wifi_retry_count++;
            FEEDER_LOGW(
                WIFI,
                "连接断开 | 正在重试 %d/%d",
                wifi_retry_count,
                WIFI_MAXIMUM_RETRY
            );
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(wifi_event_group, WIFI_FAILED_BIT);
        }
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        wifi_retry_count = 0;
        FEEDER_LOGI(
            WIFI,
            "连接成功 | IP=" IPSTR,
            IP2STR(&event->ip_info.ip)
        );
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static bool wifi_connect(void)
{
    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_config));

    ESP_ERROR_CHECK(
        esp_event_handler_register(
            WIFI_EVENT,
            ESP_EVENT_ANY_ID,
            &wifi_event_handler,
            NULL
        )
    );
    ESP_ERROR_CHECK(
        esp_event_handler_register(
            IP_EVENT,
            IP_EVENT_STA_GOT_IP,
            &wifi_event_handler,
            NULL
        )
    );

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
        pdFALSE,
        pdFALSE,
        portMAX_DELAY
    );

    if ((bits & WIFI_CONNECTED_BIT) != 0) {
        return true;
    }

    FEEDER_LOGE(WIFI, "连接失败 | 已达到重试上限");
    return false;
}

static void mqtt_event_handler(
    void *handler_args,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data
)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED: {
            atomic_fetch_add_explicit(&mqtt_connection_count, 1, memory_order_relaxed);
            mqtt_connected = true;
            FEEDER_LOGI(ONENET, "MQTT 已连接");

            char post_reply_topic[208];
            char property_set_topic[208];
            snprintf(
                post_reply_topic,
                sizeof(post_reply_topic),
                "$sys/%s/%s/thing/property/post/reply",
                ONENET_PRODUCT_ID,
                ONENET_DEVICE_NAME
            );
            snprintf(
                property_set_topic,
                sizeof(property_set_topic),
                "$sys/%s/%s/thing/property/set",
                ONENET_PRODUCT_ID,
                ONENET_DEVICE_NAME
            );

            esp_mqtt_client_subscribe(
                mqtt_client,
                post_reply_topic,
                0
            );
            esp_mqtt_client_subscribe(
                mqtt_client,
                property_set_topic,
                0
            );
            publish_schedule();
            break;
        }

        case MQTT_EVENT_DISCONNECTED:
            mqtt_connected = false;
            FEEDER_LOGW(ONENET, "MQTT 已断开");
            break;

        case MQTT_EVENT_DATA: {
            char property_set_topic[208];
            snprintf(
                property_set_topic,
                sizeof(property_set_topic),
                "$sys/%s/%s/thing/property/set",
                ONENET_PRODUCT_ID,
                ONENET_DEVICE_NAME
            );

            if (topic_equals(event, property_set_topic)) {
                FEEDER_LOGI(ONENET, "收到属性设置指令");
                handle_property_set(event->data, event->data_len);
            } else {
                const char post_reply_topic[] = "$sys/" ONENET_PRODUCT_ID "/"
                    ONENET_DEVICE_NAME "/thing/property/post/reply";
                if (topic_equals(event, post_reply_topic)) {
                    consume_property_post_reply(event->data, event->data_len);
                }
                FEEDER_LOGI(
                    ONENET,
                    "收到 MQTT 消息 | topic=%.*s, data=%.*s",
                    event->topic_len,
                    event->topic,
                    event->data_len,
                    event->data
                );
            }
            break;
        }

        case MQTT_EVENT_ERROR:
            FEEDER_LOGE(ONENET, "MQTT 连接或传输错误");
            break;

        default:
            break;
    }
}

static void mqtt_start(void)
{
    const esp_mqtt_client_config_t mqtt_config = {
        .broker.address.uri = ONENET_MQTT_URI,
        .credentials.client_id = ONENET_DEVICE_NAME,
        .credentials.username = ONENET_PRODUCT_ID,
        .credentials.authentication.password = ONENET_DEVICE_TOKEN,
        .session.keepalive = 60,
        .session.disable_clean_session = false,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_config);
    ESP_ERROR_CHECK(
        esp_mqtt_client_register_event(
            mqtt_client,
            ESP_EVENT_ANY_ID,
            mqtt_event_handler,
            NULL
        )
    );
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));
}

void app_main(void)
{
    feeder_log_boot();
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(nvs_result);
    }

    esp_err_t hardware_result = feeder_hardware_init();
    if (hardware_result != ESP_OK) {
        FEEDER_LOGW(
            HW,
            "部分外设初始化失败 | %s",
            esp_err_to_name(hardware_result)
        );
    }
    hardware_result = feeder_hardware_start_test_task();
    if (hardware_result != ESP_OK &&
        hardware_result != ESP_ERR_NOT_SUPPORTED) {
        FEEDER_LOGW(
            HW,
            "调试任务启动失败 | %s",
            esp_err_to_name(hardware_result)
        );
    }

#if FEEDER_ENABLE_IR_SENSOR
    if (hardware_result == ESP_OK &&
        xTaskCreate(infrared_report_task, "infrared_report", 4096, NULL, 4, NULL) != pdPASS) {
        FEEDER_LOGE(IR, "无法启动红外上报任务");
    }
#endif

    load_schedule();
    feed_task_gate = xSemaphoreCreateBinary();
    if (feed_task_gate != NULL) {
        xSemaphoreGive(feed_task_gate);
        if (xTaskCreate(scheduled_feed_task, "scheduled_feed", 4096,
                        NULL, 4, NULL) != pdPASS) {
            FEEDER_LOGE(FEED, "无法启动定时出粮任务");
        }
    } else {
        FEEDER_LOGE(FEED, "无法创建出粮任务信号量");
    }

    ai_task_gate = xSemaphoreCreateBinary();
    if (ai_task_gate == NULL) {
        FEEDER_LOGE(DEEPSEEK, "初始化失败 | 无法创建任务信号量");
        return;
    }
    xSemaphoreGive(ai_task_gate);

    if (!wifi_connect()) {
        return;
    }

    mqtt_start();

#if FEEDER_SIMULATE_WEIGHT
    unsigned weight_g = 0;
    TickType_t last_update = xTaskGetTickCount();
    while (true) {
        if (mqtt_connected) {
            char params[48];
            snprintf(params, sizeof(params), "{\"aif_weight\":{\"value\":%u}}",
                     weight_g);
            publish_feeder_properties(params);
            FEEDER_LOGI(ONENET, "模拟余粮 | %u g", weight_g);
        }
        weight_g = weight_g < WEIGHT_TEST_MAX_G ? weight_g + WEIGHT_TEST_STEP_G : 0;
        vTaskDelayUntil(&last_update, pdMS_TO_TICKS(WEIGHT_TEST_INTERVAL_MS));
    }
#elif FEEDER_ENABLE_HX711
    while (true) {
        feeder_hardware_snapshot_t snapshot;
        if (mqtt_connected &&
            feeder_hardware_get_snapshot(&snapshot) == ESP_OK && snapshot.weight_valid) {
            char params[64];
            snprintf(params, sizeof(params), "{\"aif_weight\":{\"value\":%.0f}}",
                     snapshot.weight_g);
            publish_feeder_properties(params);
        }
        vTaskDelay(pdMS_TO_TICKS(WEIGHT_REPORT_INTERVAL_MS));
    }
#else
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
#endif
}
#endif
