#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "dht.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#define DHT11_GPIO GPIO_NUM_4
#define MOISTURE_ADC_CHANNEL ADC_CHANNEL_6
#define RELAY_GPIO GPIO_NUM_26
#define RELAY_ACTIVE_LEVEL 0
#define RELAY_INACTIVE_LEVEL 1

#define MOISTURE_DRY_ADC 4095
#define MOISTURE_WET_ADC 1500
#define MOISTURE_START_THRESHOLD_PERCENT 30.0f
#define MOISTURE_REARM_THRESHOLD_PERCENT 35.0f
#define RAIN_SKIP_THRESHOLD_MM 1.0f
#define PUMP_MAX_RUN_MS 30000
#define WEATHER_REFRESH_MS (10 * 60 * 1000)
#define WEATHER_RETRY_MS 60000
#define WIFI_RETRY_MS 60000
#define WIFI_MAX_RETRIES 5
#define PLANT_ALERT_QUEUE_LENGTH 4
#define PLANT_ALERT_EVENT_MAX_LENGTH 160

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT BIT1

static EventGroupHandle_t s_wifi_event_group;
static int s_wifi_retry_count;
static char s_weather_response[2048];
static size_t s_weather_response_length;
static QueueHandle_t s_alert_queue;

typedef struct {
    char event[PLANT_ALERT_EVENT_MAX_LENGTH + 1];
} plant_alert_t;

typedef struct {
    bool running;
    bool armed;
    TickType_t started;
} pump_state_t;

static void enqueue_plant_alert(const char *event)
{
    if (s_alert_queue == NULL) {
        return;
    }

    plant_alert_t alert = {0};
    snprintf(alert.event, sizeof(alert.event), "%s", event);
    if (xQueueSend(s_alert_queue, &alert, 0) != pdPASS) {
        printf("Plant alert queue is full; notification was dropped.\n");
    }
}

static void plant_alert_task(void *arg);

static void start_plant_alert_task(void)
{
    if (CONFIG_PLANT_ALERT_URL[0] == '\0' ||
        CONFIG_PLANT_ALERT_API_KEY[0] == '\0') {
        printf("Node-RED alert URL or API key is not configured; alerts disabled.\n");
        return;
    }

    s_alert_queue = xQueueCreate(PLANT_ALERT_QUEUE_LENGTH,
                                 sizeof(plant_alert_t));
    if (s_alert_queue == NULL) {
        printf("Could not create plant alert queue; alerts disabled.\n");
        return;
    }

    if (xTaskCreate(plant_alert_task, "plant_alert", 8192, NULL, 4, NULL) !=
        pdPASS) {
        vQueueDelete(s_alert_queue);
        s_alert_queue = NULL;
        printf("Could not create plant alert task; alerts disabled.\n");
    }
}

static void plant_alert_task(void *arg)
{
    (void)arg;

    while (1) {
        plant_alert_t alert;
        if (xQueueReceive(s_alert_queue, &alert, portMAX_DELAY) != pdPASS) {
            continue;
        }

        cJSON *root = cJSON_CreateObject();
        if (root == NULL ||
            cJSON_AddStringToObject(root, "event", alert.event) == NULL) {
            cJSON_Delete(root);
            printf("Could not encode plant alert.\n");
            continue;
        }

        char *body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (body == NULL) {
            printf("Could not encode plant alert.\n");
            continue;
        }

        const esp_http_client_config_t config = {
            .url = CONFIG_PLANT_ALERT_URL,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 5000,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            cJSON_free(body);
            printf("Could not create Node-RED alert request.\n");
            continue;
        }

        esp_err_t err = esp_http_client_set_header(
            client, "Content-Type", "application/json");
        if (err == ESP_OK) {
            err = esp_http_client_set_header(
                client, "X-Device-Key", CONFIG_PLANT_ALERT_API_KEY);
        }
        if (err == ESP_OK) {
            err = esp_http_client_set_post_field(
                client, body, (int)strlen(body));
        }
        if (err == ESP_OK) {
            err = esp_http_client_perform(client);
        }
        int status_code = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        cJSON_free(body);

        if (err != ESP_OK || status_code != 200) {
            printf("Node-RED alert request failed: %s (HTTP %d).\n",
                   esp_err_to_name(err), status_code);
        }
    }
}

static void pump_set(bool enabled)
{
    gpio_set_level(RELAY_GPIO,
                   enabled ? RELAY_ACTIVE_LEVEL : RELAY_INACTIVE_LEVEL);
}

static void stop_pump(pump_state_t *pump, const char *reason)
{
    pump_set(false);
    if (pump->running && reason != NULL) {
        enqueue_plant_alert(reason);
    }
    pump->running = false;
}

static esp_err_t read_moisture_percent(adc_oneshot_unit_handle_t adc_handle,
                                      float *moisture_percent)
{
    int adc_raw = 0;
    esp_err_t err =
        adc_oneshot_read(adc_handle, MOISTURE_ADC_CHANNEL, &adc_raw);
    if (err != ESP_OK) {
        return err;
    }

    float percent =
        100.0f * (MOISTURE_DRY_ADC - adc_raw) /
        (float)(MOISTURE_DRY_ADC - MOISTURE_WET_ADC);
    if (percent < 0.0f) {
        percent = 0.0f;
    } else if (percent > 100.0f) {
        percent = 100.0f;
    }

    *moisture_percent = percent;
    return ESP_OK;
}

static void update_pump(pump_state_t *pump, bool weather_valid,
                        float rain_next_six_hours_mm, float moisture_percent,
                        TickType_t now)
{
    if (pump->running &&
        now - pump->started >= pdMS_TO_TICKS(PUMP_MAX_RUN_MS)) {
        stop_pump(pump, "Pump stopped at the 30-second safety limit");
        printf("Pump stopped: 30-second safety limit reached.\n");
    }

    if (pump->running &&
        (!weather_valid ||
         rain_next_six_hours_mm >= RAIN_SKIP_THRESHOLD_MM ||
         moisture_percent >= MOISTURE_REARM_THRESHOLD_PERCENT)) {
        stop_pump(pump, "Pump stopped because watering conditions changed");
    }

    if (!pump->armed &&
        moisture_percent >= MOISTURE_REARM_THRESHOLD_PERCENT) {
        pump->armed = true;
    }

    if (!pump->running && pump->armed && weather_valid &&
        rain_next_six_hours_mm < RAIN_SKIP_THRESHOLD_MM &&
        moisture_percent <= MOISTURE_START_THRESHOLD_PERCENT) {
        pump_set(true);
        pump->running = true;
        pump->armed = false;
        pump->started = now;
        enqueue_plant_alert(
            "Pump started: soil is dry and forecast rain is below 1 mm");
        printf("Pump started: soil is dry and forecast rain is below 1 mm.\n");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT &&
               event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        if (s_wifi_retry_count < WIFI_MAX_RETRIES) {
            s_wifi_retry_count++;
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAILED_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_wifi_retry_count = 0;
        xEventGroupClearBits(s_wifi_event_group, WIFI_FAILED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        enqueue_plant_alert("Wi-Fi connected");
    }
}

static bool wifi_start(void)
{
    if (CONFIG_WEATHER_WIFI_SSID[0] == '\0') {
        printf("Wi-Fi SSID is not configured; automatic watering disabled.\n");
        return false;
    }

    wifi_config_t wifi_config = {0};
    size_t ssid_length = strlen(CONFIG_WEATHER_WIFI_SSID);
    size_t password_length = strlen(CONFIG_WEATHER_WIFI_PASSWORD);
    if (ssid_length >= sizeof(wifi_config.sta.ssid) ||
        password_length >= sizeof(wifi_config.sta.password)) {
        printf("Wi-Fi credentials exceed ESP32 limits; automatic watering disabled.\n");
        return false;
    }
    memcpy(wifi_config.sta.ssid, CONFIG_WEATHER_WIFI_SSID, ssid_length + 1);
    memcpy(wifi_config.sta.password, CONFIG_WEATHER_WIFI_PASSWORD,
           password_length + 1);

    s_wifi_event_group = xEventGroupCreate();
    if (s_wifi_event_group == NULL) {
        printf("Could not create Wi-Fi event group.\n");
        return false;
    }

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));
    if ((bits & WIFI_CONNECTED_BIT) != 0) {
        printf("Connected to Wi-Fi.\n");
        return true;
    }

    printf("Wi-Fi connection is not available yet; pump will stay off until weather data is received.\n");
    return false;
}

static esp_err_t weather_http_event_handler(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }

    if (event->data_len < 0 ||
        (size_t)event->data_len >=
            sizeof(s_weather_response) - s_weather_response_length) {
        return ESP_ERR_NO_MEM;
    }

    memcpy(s_weather_response + s_weather_response_length, event->data,
           (size_t)event->data_len);
    s_weather_response_length += (size_t)event->data_len;
    s_weather_response[s_weather_response_length] = '\0';
    return ESP_OK;
}

static bool sync_system_time(void)
{
    static bool sntp_initialized;
    if (!sntp_initialized) {
        const esp_sntp_config_t config =
            ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_err_t err = esp_netif_sntp_init(&config);
        if (err != ESP_OK) {
            printf("SNTP initialization failed: %s\n", esp_err_to_name(err));
            return false;
        }
        sntp_initialized = true;
    }

    esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
    if (err != ESP_OK) {
        printf("System clock sync failed: %s\n", esp_err_to_name(err));
        return false;
    }
    return true;
}

static esp_err_t fetch_next_six_hours_rain(float *rain_mm)
{
    static const char url[] =
        "https://api.open-meteo.com/v1/forecast?"
        "latitude=31.22053&longitude=75.76772"
        "&hourly=precipitation&forecast_hours=7"
        "&timezone=Asia%2FKolkata";

    s_weather_response_length = 0;
    s_weather_response[0] = '\0';

    const esp_http_client_config_t config = {
        .url = url,
        .event_handler = weather_http_event_handler,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        return err;
    }
    if (status_code != 200) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *root = cJSON_Parse(s_weather_response);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *hourly = cJSON_GetObjectItemCaseSensitive(root, "hourly");
    cJSON *precipitation =
        cJSON_GetObjectItemCaseSensitive(hourly, "precipitation");
    if (!cJSON_IsArray(precipitation) ||
        cJSON_GetArraySize(precipitation) < 7) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    float total_mm = 0.0f;
    for (int i = 1; i <= 6; i++) {
        cJSON *hour = cJSON_GetArrayItem(precipitation, i);
        if (!cJSON_IsNumber(hour)) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_RESPONSE;
        }
        total_mm += (float)hour->valuedouble;
    }

    cJSON_Delete(root);
    *rain_mm = total_mm;
    return ESP_OK;
}

void app_main(void)
{
    const gpio_config_t relay_config = {
        .pin_bit_mask = 1ULL << RELAY_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&relay_config));
    pump_set(false);

    adc_oneshot_unit_handle_t adc_handle;
    const adc_oneshot_unit_init_cfg_t adc_unit_config = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&adc_unit_config, &adc_handle));

    const adc_oneshot_chan_cfg_t adc_channel_config = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(
        adc_handle, MOISTURE_ADC_CHANNEL, &adc_channel_config));

    start_plant_alert_task();

    bool wifi_connected = wifi_start();
    bool time_synced = false;
    bool weather_valid = false;
    bool weather_attempted = false;
    pump_state_t pump = {.armed = true};
    float rain_next_six_hours_mm = 0.0f;
    TickType_t last_weather_attempt = 0;
    TickType_t last_wifi_retry = xTaskGetTickCount();

    while (1) {
        TickType_t now = xTaskGetTickCount();
        if (s_wifi_event_group != NULL) {
            EventBits_t wifi_bits = xEventGroupGetBits(s_wifi_event_group);
            wifi_connected = (wifi_bits & WIFI_CONNECTED_BIT) != 0;
        }

        if (!wifi_connected) {
            weather_valid = false;
            stop_pump(&pump, "Pump stopped because Wi-Fi disconnected");
            if (s_wifi_event_group != NULL &&
                now - last_wifi_retry >= pdMS_TO_TICKS(WIFI_RETRY_MS)) {
                s_wifi_retry_count = 0;
                xEventGroupClearBits(s_wifi_event_group, WIFI_FAILED_BIT);
                esp_wifi_connect();
                last_wifi_retry = now;
            }
        } else if (!weather_attempted ||
                   (!weather_valid &&
                    now - last_weather_attempt >=
                        pdMS_TO_TICKS(WEATHER_RETRY_MS)) ||
                   (weather_valid &&
                    now - last_weather_attempt >=
                        pdMS_TO_TICKS(WEATHER_REFRESH_MS))) {
            weather_attempted = true;
            last_weather_attempt = now;
            if (!time_synced) {
                time_synced = sync_system_time();
            }
            esp_err_t weather_err = time_synced
                ? fetch_next_six_hours_rain(&rain_next_six_hours_mm)
                : ESP_ERR_INVALID_STATE;
            weather_valid = weather_err == ESP_OK;
            if (weather_valid) {
                printf("Open-Meteo forecast: %.2f mm precipitation in the next 6 hours.\n",
                       rain_next_six_hours_mm);
            } else {
                printf("Weather request failed: %s; pump will stay off.\n",
                       esp_err_to_name(weather_err));
            }
        }

        float moisture_percent;
        esp_err_t adc_err =
            read_moisture_percent(adc_handle, &moisture_percent);
        if (adc_err != ESP_OK) {
            stop_pump(&pump,
                      "Pump stopped because moisture sensor read failed");
            printf("Moisture ADC read failed: %s; pump turned off.\n",
                   esp_err_to_name(adc_err));
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        float humidity;
        float temperature;
        esp_err_t dht_err = dht_read_float_data(
            DHT_TYPE_DHT11, DHT11_GPIO, &humidity, &temperature);

        now = xTaskGetTickCount();
        update_pump(&pump, weather_valid, rain_next_six_hours_mm,
                    moisture_percent, now);

        if (weather_valid) {
            printf("Moisture: %.1f%% | Rain next 6h: %.2f mm | Pump: %s",
                   moisture_percent, rain_next_six_hours_mm,
                   pump.running ? "ON" : "OFF");
        } else {
            printf("Moisture: %.1f%% | Rain next 6h: unavailable | Pump: OFF",
                   moisture_percent);
        }

        if (dht_err == ESP_OK) {
            printf(" | DHT11: %.1f%% RH, %.1f C\n", humidity, temperature);
        } else {
            printf(" | DHT11 read failed: %s\n", esp_err_to_name(dht_err));
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
