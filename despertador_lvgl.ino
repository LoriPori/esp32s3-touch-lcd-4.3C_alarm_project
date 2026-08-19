/*
 * despertador_lvgl.ino
 */

#include "src/lvgl_port/lvgl_port.h"
#include "src/rtc_pcf85063a/rtc_pcf85063a.h"
#include "src/speaker_microphone/codec_dev.h"
#include "src/user_sd/user_sd.h"
#include <FS.h>
#include <SD_MMC.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <sys/time.h>
#include "icons.h"

// ================ Wi-Fi & OpenWeather ================

// Preenche estes três valores antes de compilar.  Não coloques credenciais
// reais no repositório.
const char *WIFI_SSID = "MY_SSID";
const char *WIFI_PASS = "WIFI_PASS";
const char *OPENWEATHER_API_KEY = "MY_API_KEY";

// O valor tem de estar codificado para um URL (espaço = %20).
const char *OPENWEATHER_CITY = "Vila%20Franca%20de%20Xira";
const char *OPENWEATHER_COUNTRY = "PT";

#define WEATHER_UPDATE_INTERVAL_MS (15UL * 60UL * 1000UL)
#define WIFI_CONNECT_TIMEOUT_MS    20000UL

// ================ NTP (sincronizacao do RTC) ================
// O PCF85063A continua a ser a fonte de tempo do relogio, mas passa a ser
// acertado pela rede sempre que ha Wi-Fi.  Assim deixa de ser preciso gravar
// a hora a mao e a deriva do cristal e corrigida periodicamente.
#define NTP_SERVER_1 "pool.ntp.org"
#define NTP_SERVER_2 "0.pt.pool.ntp.org"
#define NTP_SERVER_3 "time.google.com"

// Fuso horario de Portugal continental em formato POSIX TZ:
// WET (UTC+0) no inverno, WEST (UTC+1) do ultimo domingo de marco ao ultimo
// domingo de outubro.  O ESP32 trata sozinho da mudanca de hora.
#define TZ_PORTUGAL "WET0WEST,M3.5.0/1,M10.5.0/2"

#define NTP_WAIT_MS            10000UL              // espera maxima pela 1a resposta
#define NTP_RESYNC_INTERVAL_MS (6UL * 60UL * 60UL * 1000UL)  // reacerta de 6 em 6 h

#define WEATHER_LOCATION_MAX 48

struct WeatherState {
    float temperature;
    // Ponteiro para uma das strings UTF-8 definidas em icons.h (macros WI_*).
    // Cada string ocupa 3 bytes + '\0' e vive na flash; o ponteiro e sempre
    // valido (ou NULL enquanto nao ha leitura valida).
    const char *icon;
    bool valid;
    // Nome da localidade devolvida pela OpenWeather (ja em ASCII simples,
    // porque as fontes Montserrat embutidas nao trazem glifos acentuados).
    char location[WEATHER_LOCATION_MAX];
};

// A tarefa de rede e a tarefa de LVGL correm em cores diferentes.  Este
// spinlock evita que a interface leia um estado meteorológico a meio de uma
// atualização.
static portMUX_TYPE weather_state_mux = portMUX_INITIALIZER_UNLOCKED;
static WeatherState weather_state = {0.0f, NULL, false, ""};

// Localizacao a mostrar enquanto nao ha resposta valida da OpenWeather
// (derivada de OPENWEATHER_CITY/OPENWEATHER_COUNTRY, com o %20 descodificado).
static char fallback_location[WEATHER_LOCATION_MAX] = "";

// ---- Passagem da hora NTP da tarefa de rede para a tarefa do LVGL ----
// O acesso I2C ao RTC fica todo concentrado na tarefa do LVGL (update_clock);
// a tarefa de rede limita-se a deixar aqui a data/hora obtida por NTP.
static portMUX_TYPE ntp_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool ntp_pending = false;
static datetime_t ntp_pending_dt;
static volatile bool rtc_synced = false;
// Hora atual em cache, para a tarefa de rede saber se e dia ou noite sem
// precisar de tocar no barramento I2C.
static volatile uint8_t ui_hour_cache = 12;

// Fonte customizada (se falhar o arranque, substitui por &lv_font_montserrat_48)
LV_FONT_DECLARE(ws_font_clock_90);
LV_FONT_DECLARE(ws_font_clock_120);

// Tamanhos de fonte de acordo com a prioridade
#define FONT_LOW    (&lv_font_montserrat_16)
#define FONT_MEDIUM (&lv_font_montserrat_26)
#define FONT_HIGH   (&lv_font_montserrat_44)

// ================= TEMA =================
#define COLOR_BG        0x0d0d0f
#define COLOR_BG_PANEL  0x17181c
#define COLOR_BG_ITEM   0x212227
#define COLOR_ACCENT    0x2f80ed   // azul
#define COLOR_TEXT      0xffffff
#define COLOR_TEXT_DIM  0x8a8a90
#define COLOR_DANGER    0xe0555f

// ================= LAYOUT =================
#define SIDEBAR_W       200
// Primeiro separador da barra lateral: fica abaixo do botao hamburger
// (12 px de margem + 44 px de altura do botao + folga).
#define SIDEBAR_BTN_TOP  76
#define SIDEBAR_BTN_STEP 65
#define SIDEBAR_BTN_Y(i) (SIDEBAR_BTN_TOP + (i) * SIDEBAR_BTN_STEP)
#define SCREEN_W        800
#define SCREEN_H        480
#define ANIM_MS         220
#define DIM_TIMEOUT_MS  7000
#define DIM_BRIGHTNESS  5
#define FULL_BRIGHTNESS 100

// ================= LISTA DE SONS NO CARTÃO SD =================
static const char *SOUND_FILES[] = {
    "alarm1_rah.wav",
    "alarm1_chill.wav",
    "alarm_song1.wav",
    "alarm_song2.wav",
    "alarm_song3.wav",
    "alarm_regular.wav",
    "alarm_tech.wav"
};
#define SOUND_FILES_COUNT (sizeof(SOUND_FILES) / sizeof(SOUND_FILES[0]))

// ================= MODELO DE DADOS DOS ALARMES =================
#define MAX_ALARMS 10

enum RepeatMode { REPEAT_ONCE = 0, REPEAT_DAILY = 1, REPEAT_CUSTOM = 2 };
enum AlarmState { ALARM_IDLE, ALARM_RINGING, ALARM_SNOOZED };

static AlarmState alarm_state = ALARM_IDLE;
static int ringing_alarm_index = -1;

static uint32_t last_alarm_key = 0;
static bool snooze_active = false;
static uint32_t snooze_due_millis = 0;

struct Alarm {
    bool active;
    uint8_t hour;
    uint8_t minute;
    RepeatMode repeat;
    bool days[7];
    char sound_file[32];
};

static Alarm alarms[MAX_ALARMS];
static int editing_index = -1;

static const char *DAY_ABBR[7] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};

// ================= PLAYER DE AUDIO =================
static File audio_file;
static bool audio_playing = false;
static uint32_t audio_data_remaining = 0;
static uint8_t audio_buffer[4096];

static void start_audio_playback(const char *filename)
{
    if (audio_playing) {
        audio_file.close();
        audio_playing = false;
    }

    char path[64];
    snprintf(path, sizeof(path), "/alarm_sounds/%s", filename);

    if (SD_MMC.exists(path)) {
        audio_file = SD_MMC.open(path, "r");
    } else {
        Serial.printf("Ficheiro de audio nao encontrado no SD: %s\n", path);
        return;
    }

    if (!audio_file) {
        Serial.printf("Falha ao abrir o ficheiro: %s\n", path);
        return;
    }

    // Ignora o cabeçalho WAV (44 bytes standard PCM)
    if (audio_file.size() > 44) {
        audio_file.seek(44);
        audio_data_remaining = audio_file.size() - 44;
        audio_playing = true;
        Serial.printf("A reproduzir alarme: %s (%u bytes)\n", path, audio_data_remaining);
    } else {
        audio_file.close();
    }
}

static void show_alarm_overlay(int alarm_index);

static int alarm_add(const Alarm &a)
{
    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarms[i].active) {
            alarms[i] = a;
            alarms[i].active = true;
            return i;
        }
    }
    return -1;
}

static void alarm_get_days_summary(const Alarm &a, char *buf, size_t buf_size)
{
    if (a.repeat == REPEAT_ONCE) {
        snprintf(buf, buf_size, "Uma vez");
        return;
    }
    if (a.repeat == REPEAT_DAILY) {
        snprintf(buf, buf_size, "Diariamente");
        return;
    }
    buf[0] = '\0';
    bool first = true;
    for (int i = 0; i < 7; i++) {
        if (a.days[i]) {
            if (!first) strncat(buf, " ", buf_size - strlen(buf) - 1);
            strncat(buf, DAY_ABBR[i], buf_size - strlen(buf) - 1);
            first = false;
        }
    }
    if (first) snprintf(buf, buf_size, "Sem dias selecionados");
}

// ================= BATERIA (STUB) =================
static uint8_t get_battery_percent(void) { return 100; }

static const char *battery_icon_for(uint8_t percent)
{
    if (percent > 80) return LV_SYMBOL_BATTERY_FULL;
    if (percent > 60) return LV_SYMBOL_BATTERY_3;
    if (percent > 40) return LV_SYMBOL_BATTERY_2;
    if (percent > 20) return LV_SYMBOL_BATTERY_1;
    return LV_SYMBOL_BATTERY_EMPTY;
}

// ================= ESTADO GLOBAL DA UI =================
enum AppPage { PAGE_CLOCK, PAGE_ALARMS_LIST, PAGE_ALARM_EDIT, PAGE_WEATHER, PAGE_NEWS };

static lv_obj_t *page_clock;
static lv_obj_t *page_alarms_list;
static lv_obj_t *page_alarm_edit;
static lv_obj_t *page_weather;
static lv_obj_t *label_weather_temp;
static lv_obj_t *label_weather_location;
static lv_obj_t *page_news;

static lv_obj_t *alarm_overlay;
static lv_obj_t *alarm_overlay_panel;
static lv_obj_t *alarm_overlay_title;
static lv_obj_t *alarm_overlay_time;
static lv_obj_t *alarm_overlay_sound;
static lv_obj_t *alarm_btn_mute;
static lv_obj_t *alarm_btn_snooze;
static lv_obj_t *alarm_btn_stop;

static lv_obj_t *sidebar;
static lv_obj_t *main_area;
static lv_obj_t *btn_menu;
static lv_obj_t *label_greeting;
static lv_obj_t *label_time;
static lv_obj_t *label_date;
static bool sidebar_open = false;
static bool screen_dimmed = false;
static void set_backlight(uint8_t brightness);

// Elementos da barra de estado (Topo Direito)
static lv_obj_t *topbar_weather_icon;
static lv_obj_t *topbar_weather_status;
static lv_obj_t *topbar_temp_label;
static lv_obj_t *topbar_batt_label;

static lv_obj_t *alarms_list_container;

// O Wi-Fi e necessario tanto para a meteorologia como para o NTP, por isso a
// verificacao das credenciais esta separada da chave da OpenWeather.
static bool wifi_credentials_configured(void)
{
    return strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0 && strcmp(WIFI_SSID, "MY_SSID") != 0 &&
           strcmp(WIFI_PASS, "YOUR_WIFI_PASSWORD") != 0 && strcmp(WIFI_PASS, "WIFI_PASS") != 0;
}

static bool weather_credentials_configured(void)
{
    return wifi_credentials_configured() &&
           strcmp(OPENWEATHER_API_KEY, "YOUR_OPENWEATHER_API_KEY") != 0 &&
           strcmp(OPENWEATHER_API_KEY, "MY_API_KEY") != 0;
}

// As fontes Montserrat embutidas no LVGL so trazem ASCII (mais o simbolo de
// grau e os LV_SYMBOL_*).  Nomes como "Povoa de Santa Iria" chegam da API em
// UTF-8 com acentos, que apareceriam como caixas vazias -> converte-se para
// ASCII simples antes de mostrar.
static void utf8_to_ascii(const char *src_str, char *dst, size_t dst_size)
{
    static const char latin1_fold[] =
        "AAAAAAAC" "EEEEIIII" "DNOOOOOx" "OUUUUYPs"
        "aaaaaaac" "eeeeiiii" "dnooooo/" "ouuuuypy";

    if (dst == NULL || dst_size == 0) return;
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src_str; *p && o + 1 < dst_size; p++) {
        if (*p < 0x80) {                                   // ASCII puro
            dst[o++] = (char)*p;
        } else if ((*p == 0xC3) && p[1] != '\0') {          // Latin-1 acentuado
            dst[o++] = latin1_fold[p[1] & 0x3F];
            p++;
        } else if ((*p & 0xE0) == 0xC0 && p[1] != '\0') {   // outro par de 2 bytes
            p++;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {   // sequencia de 3 bytes
            p += 2;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            p += 3;
        }
    }
    dst[o] = '\0';
}

// Descodifica a cidade tal como ela esta escrita para o URL ("%20" -> espaco).
static void url_decode(const char *src_str, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    size_t o = 0;
    for (const char *p = src_str; *p && o + 1 < dst_size; p++) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], '\0'};
            dst[o++] = (char)strtol(hex, NULL, 16);
            p += 2;
        } else if (*p == '+') {
            dst[o++] = ' ';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

// Monta "Cidade, PT" a partir das constantes de configuracao.
static void build_fallback_location(void)
{
    char decoded[WEATHER_LOCATION_MAX] = "";
    url_decode(OPENWEATHER_CITY, decoded, sizeof(decoded));

    char plain[WEATHER_LOCATION_MAX] = "";
    utf8_to_ascii(decoded, plain, sizeof(plain));

    snprintf(fallback_location, sizeof(fallback_location), "%s, %s", plain, OPENWEATHER_COUNTRY);
}

// location == NULL mantem a ultima localizacao conhecida.
static void weather_publish(float temperature, const char *icon, bool valid, const char *location)
{
    char plain[WEATHER_LOCATION_MAX];
    bool has_location = (location != NULL && location[0] != '\0');
    if (has_location) utf8_to_ascii(location, plain, sizeof(plain));

    portENTER_CRITICAL(&weather_state_mux);
    weather_state.temperature = temperature;
    weather_state.valid = valid;
    weather_state.icon = icon;
    if (has_location) {
        strncpy(weather_state.location, plain, sizeof(weather_state.location) - 1);
        weather_state.location[sizeof(weather_state.location) - 1] = '\0';
    }
    portEXIT_CRITICAL(&weather_state_mux);
}

static WeatherState weather_snapshot(void)
{
    WeatherState snapshot;
    portENTER_CRITICAL(&weather_state_mux);
    snapshot = weather_state;
    portEXIT_CRITICAL(&weather_state_mux);
    return snapshot;
}

// Mapeia o "id" de condição da OpenWeather (e o indicador dia/noite que a
// própria API já devolve) para um glifo da fonte wi_weather_18 (icons.h).
// Os intervalos de id seguem a documentação oficial da OpenWeather:
// https://openweathermap.org/weather-conditions
static const char *weather_icon_for(int weather_id, bool is_night)
{
    if (weather_id >= 200 && weather_id < 300)                                          // trovoada
        return is_night ? WI_NIGHT_THUNDERSTORM : WI_DAY_THUNDERSTORM;
    if (weather_id >= 300 && weather_id < 600) {                                        // chuvisco/chuva
        const bool heavy = (weather_id == 502 || weather_id == 503 || weather_id == 504 ||
                             weather_id == 522 || weather_id == 531);
        if (heavy) return is_night ? WI_NIGHT_SHOWERS : WI_DAY_SHOWERS;
        return is_night ? WI_NIGHT_RAIN : WI_DAY_RAIN;
    }
    if (weather_id >= 600 && weather_id < 700)                                          // neve
        return is_night ? WI_NIGHT_SNOW : WI_DAY_SNOW;
    if (weather_id >= 700 && weather_id < 800)                                          // neblina/nevoeiro/vento
        return is_night ? WI_NIGHT_FOG : WI_DAY_FOG;
    if (weather_id == 800)                                                              // céu limpo
        return is_night ? WI_NIGHT_CLEAR : WI_DAY_SUNNY;
    if (weather_id == 801 || weather_id == 802)                                         // poucas/dispersas nuvens
        return is_night ? WI_NIGHT_CLOUDY : WI_DAY_CLOUDY;
    return WI_CLOUDY;                                                                   // 803/804 e resposta inesperada
}

static uint32_t make_alarm_key(const datetime_t &now)
{
    return ((uint32_t)now.year * 100000000UL) +
           ((uint32_t)now.month * 1000000UL) +
           ((uint32_t)now.day * 10000UL) +
           ((uint32_t)now.hour * 100UL) +
           (uint32_t)now.min;
}

static int weekday_from_date(int year, int month, int day)
{
    if (month < 3) {
        month += 12;
        year--;
    }
    int k = year % 100;
    int j = year / 100;
    int h = (day + (13 * (month + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;
    return (h + 6) % 7;
}

static bool alarm_matches_now(const Alarm &alarm, const datetime_t &now)
{
    if (!alarm.active) return false;
    if (alarm.hour != now.hour || alarm.minute != now.min) return false;

    switch (alarm.repeat) {
        case REPEAT_ONCE: return true;
        case REPEAT_DAILY: return true;
        case REPEAT_CUSTOM: {
            int weekday = weekday_from_date(now.year, now.month, now.day);
            return alarm.days[weekday];
        }
    }
    return false;
}

static void check_alarms(const datetime_t &now)
{
    if (snooze_active && alarm_state == ALARM_IDLE) {
        if ((int32_t)(millis() - snooze_due_millis) >= 0) {
            snooze_active = false;
            alarm_state = ALARM_RINGING;
            set_backlight(FULL_BRIGHTNESS);
            screen_dimmed = false;
            show_alarm_overlay(ringing_alarm_index);
            if (ringing_alarm_index >= 0 && ringing_alarm_index < MAX_ALARMS) {
                start_audio_playback(alarms[ringing_alarm_index].sound_file);
            }
        }
    }

    if (alarm_state != ALARM_IDLE) return;

    uint32_t key = make_alarm_key(now);
    if (key == last_alarm_key) return;

    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarm_matches_now(alarms[i], now)) continue;

        alarm_state = ALARM_RINGING;
        ringing_alarm_index = i;
        last_alarm_key = key;

        set_backlight(FULL_BRIGHTNESS);
        screen_dimmed = false;
        show_alarm_overlay(i);
        start_audio_playback(alarms[i].sound_file);
        break;
    }
}

static lv_obj_t *hour_roller;
static lv_obj_t *minute_roller;
static lv_obj_t *repeat_matrix;
static lv_obj_t *day_matrix;
static lv_obj_t *sound_dropdown;

static void show_page(AppPage p);
static void refresh_alarms_list(void);
static void populate_edit_form(int index);
static void sync_day_matrix_visibility(void);
static void hide_alarm_overlay(void);
static void alarm_btn_mute_cb(lv_event_t *e);
static void alarm_btn_snooze_cb(lv_event_t *e);
static void alarm_btn_stop_cb(lv_event_t *e);

static void topbar_create(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, 180, 48);
    lv_obj_align(bar, LV_ALIGN_TOP_RIGHT, -12, 12);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 10, LV_PART_MAIN);
    lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 8, LV_PART_MAIN);

    // Ícone meteorológico renderizado como glifo da fonte wi_weather_18.
    topbar_weather_icon = lv_label_create(bar);
    lv_label_set_text(topbar_weather_icon, "");
    lv_obj_set_style_text_font(topbar_weather_icon, &wi_weather_18, LV_PART_MAIN);
    lv_obj_set_style_text_color(topbar_weather_icon, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_add_flag(topbar_weather_icon, LV_OBJ_FLAG_HIDDEN); // só aparece após a 1ª leitura válida

    // Mantém uma indicação útil quando não há credenciais, ligação ou cartão.
    topbar_weather_status = lv_label_create(bar);
    lv_label_set_text(topbar_weather_status, LV_SYMBOL_WIFI " --");
    lv_obj_set_style_text_font(topbar_weather_status, FONT_LOW, LV_PART_MAIN);
    lv_obj_set_style_text_color(topbar_weather_status, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);

    // Placeholder do Texto da Temperatura
    topbar_temp_label = lv_label_create(bar);
    lv_label_set_text(topbar_temp_label, "--°C");
    lv_obj_set_style_text_font(topbar_temp_label, FONT_LOW, LV_PART_MAIN);
    lv_obj_set_style_text_color(topbar_temp_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);

    // Indicador da Bateria
    topbar_batt_label = lv_label_create(bar);
    lv_label_set_text(topbar_batt_label, LV_SYMBOL_BATTERY_FULL);
    lv_obj_set_style_text_font(topbar_batt_label, FONT_LOW, LV_PART_MAIN);
    lv_obj_set_style_text_color(topbar_batt_label, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);

    lv_obj_move_foreground(bar);
}

static void topbar_update(void)
{
    lv_label_set_text(topbar_batt_label, battery_icon_for(get_battery_percent()));

    const WeatherState weather = weather_snapshot();
    char temp_str[16];
    if (!weather.valid) {
        snprintf(temp_str, sizeof(temp_str), "--°C");
    } else {
        snprintf(temp_str, sizeof(temp_str), "%.1f°C", weather.temperature);
    }
    lv_label_set_text(topbar_temp_label, temp_str);
    if (label_weather_temp != NULL) {
        lv_label_set_text(label_weather_temp, temp_str);
    }

    // Localizacao atual (texto dim, por baixo da temperatura da pagina
    // METEOROLOGIA).  Usa o nome devolvido pela OpenWeather e, enquanto nao
    // houver resposta valida, a cidade configurada no topo do ficheiro.
    if (label_weather_location != NULL) {
        const char *location = (weather.location[0] != '\0') ? weather.location : fallback_location;
        char location_str[WEATHER_LOCATION_MAX + 8];
        snprintf(location_str, sizeof(location_str), LV_SYMBOL_GPS "  %s",
                 (location[0] != '\0') ? location : "Localizacao desconhecida");
        lv_label_set_text(label_weather_location, location_str);
    }

    if (weather.valid && weather.icon != NULL) {
        lv_label_set_text(topbar_weather_icon, weather.icon);
        lv_obj_clear_flag(topbar_weather_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(topbar_weather_status, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(topbar_weather_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(topbar_weather_status, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(topbar_weather_status,
                          weather_credentials_configured() ? LV_SYMBOL_WIFI " --" : "Wi-Fi");
    }
}

static void anim_x_cb(void *obj, int32_t v) { lv_obj_set_x((lv_obj_t *)obj, v); }
static void anim_w_cb(void *obj, int32_t v) { lv_obj_set_width((lv_obj_t *)obj, v); }

static void run_anim(lv_obj_t *var, int32_t from, int32_t to, lv_anim_exec_xcb_t cb)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, ANIM_MS);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void hide_sidebar_cb(void *obj, int32_t value)
{
    if (!sidebar_open && value == 1) {
        lv_obj_add_flag((lv_obj_t *)obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static void toggle_sidebar(void)
{
    sidebar_open = !sidebar_open;
    if (sidebar_open) {
        lv_obj_clear_flag(sidebar, LV_OBJ_FLAG_HIDDEN);
        run_anim(sidebar, -SIDEBAR_W, 0, anim_x_cb);
        run_anim(main_area, 0, SIDEBAR_W, anim_x_cb);
        run_anim(main_area, SCREEN_W, SCREEN_W - SIDEBAR_W, anim_w_cb);
    } else {
        run_anim(sidebar, 0, -SIDEBAR_W, anim_x_cb);
        run_anim(main_area, SIDEBAR_W, 0, anim_x_cb);
        run_anim(main_area, SCREEN_W - SIDEBAR_W, SCREEN_W, anim_w_cb);

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, sidebar);
        lv_anim_set_values(&a, 0, 1);
        lv_anim_set_time(&a, ANIM_MS);
        lv_anim_set_exec_cb(&a, hide_sidebar_cb);
        lv_anim_start(&a);
    }
}

static void reset_sidebar_instant(void)
{
    sidebar_open = false;
    lv_obj_add_flag(sidebar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_x(sidebar, -SIDEBAR_W);
    lv_obj_set_x(main_area, 0);
    lv_obj_set_width(main_area, SCREEN_W);
}

static void btn_menu_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) toggle_sidebar();
}

static void sidebar_meteorologia_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    reset_sidebar_instant();
    show_page(PAGE_WEATHER);
}

static void sidebar_noticias_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    reset_sidebar_instant();
    show_page(PAGE_NEWS);
}

static void sidebar_alarmes_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    reset_sidebar_instant();
    show_page(PAGE_ALARMS_LIST);
}

static void sidebar_definicoes_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    Serial.println("DEFINICOES: pagina ainda nao implementada.");
}

static lv_obj_t *create_sidebar_button(lv_obj_t *parent, const char *text, int y, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, SIDEBAR_W - 40, 50);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 10, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, FONT_LOW, LV_PART_MAIN);
    lv_obj_center(label);
    return btn;
}



static void build_page_clock(lv_obj_t *parent)
{
    page_clock = lv_obj_create(parent);
    lv_obj_set_size(page_clock, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(page_clock, 0, 0);
    lv_obj_set_style_bg_color(page_clock, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(page_clock, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(page_clock, 0, LV_PART_MAIN);
    lv_obj_clear_flag(page_clock, LV_OBJ_FLAG_SCROLLABLE);

    sidebar = lv_obj_create(page_clock);
    lv_obj_set_size(sidebar, SIDEBAR_W, SCREEN_H);
    lv_obj_set_pos(sidebar, -SIDEBAR_W, 0);
    lv_obj_add_flag(sidebar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(sidebar, lv_color_hex(COLOR_BG_PANEL), LV_PART_MAIN);
    lv_obj_set_style_radius(sidebar, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(sidebar, 0, LV_PART_MAIN);
    lv_obj_clear_flag(sidebar, LV_OBJ_FLAG_SCROLLABLE);

    // Os separadores comecam abaixo do botao hamburger (12 + 44 px de altura
    // + margem), caso contrario o primeiro ficava por baixo dele.
    create_sidebar_button(sidebar, LV_SYMBOL_BELL "  ALARMES",       SIDEBAR_BTN_Y(0), sidebar_alarmes_cb);
    create_sidebar_button(sidebar, LV_SYMBOL_IMAGE "  METEOROLOGIA", SIDEBAR_BTN_Y(1), sidebar_meteorologia_cb);
    create_sidebar_button(sidebar, LV_SYMBOL_FILE "  NOTICIAS",      SIDEBAR_BTN_Y(2), sidebar_noticias_cb);
    create_sidebar_button(sidebar, LV_SYMBOL_SETTINGS "  DEFINICOES", SIDEBAR_BTN_Y(3), sidebar_definicoes_cb);

    main_area = lv_obj_create(page_clock);
    lv_obj_set_size(main_area, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(main_area, 0, 0);
    lv_obj_set_style_bg_opa(main_area, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(main_area, 0, LV_PART_MAIN);
    lv_obj_clear_flag(main_area, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_flex_flow(main_area, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(main_area, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    label_greeting = lv_label_create(main_area);
    lv_label_set_text(label_greeting, "BOM DIA");
    lv_obj_set_style_text_font(label_greeting, FONT_HIGH, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_greeting, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(label_greeting, 6, LV_PART_MAIN);

    label_time = lv_label_create(main_area);
    lv_label_set_text(label_time, "00:00:00");
    lv_obj_set_style_text_font(label_time, &ws_font_clock_120, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_time, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);

    label_date = lv_label_create(main_area);
    lv_label_set_text(label_date, "--/--/----");
    lv_obj_set_style_text_font(label_date, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_date, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_set_style_pad_top(label_date, 10, LV_PART_MAIN);

    btn_menu = lv_btn_create(page_clock);
    lv_obj_set_size(btn_menu, 44, 44);
    lv_obj_align(btn_menu, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_set_style_bg_color(btn_menu, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_add_event_cb(btn_menu, btn_menu_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_move_foreground(btn_menu);

    lv_obj_t *icon = lv_label_create(btn_menu);
    lv_label_set_text(icon, LV_SYMBOL_LIST);
    lv_obj_center(icon);
}

static void alarm_edit_btn_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    editing_index = idx;
    populate_edit_form(idx);
    show_page(PAGE_ALARM_EDIT);
}

static void alarm_delete_btn_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    alarms[idx].active = false;
    refresh_alarms_list();
}

static void btn_add_alarm_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    editing_index = -1;
    populate_edit_form(-1);
    show_page(PAGE_ALARM_EDIT);
}

static void btn_back_to_clock_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    show_page(PAGE_CLOCK);
}

static void refresh_alarms_list(void)
{
    lv_obj_clean(alarms_list_container);
    bool any = false;

    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarms[i].active) continue;
        any = true;

        lv_obj_t *row = lv_obj_create(alarms_list_container);
        lv_obj_set_size(row, LV_PCT(100), 64);
        lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
        lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(row, 10, LV_PART_MAIN);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(row, 16, LV_PART_MAIN);
        lv_obj_set_style_pad_right(row, 16, LV_PART_MAIN);

        lv_obj_t *info = lv_obj_create(row);
        lv_obj_set_size(info, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(info, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(info, 0, LV_PART_MAIN);
        lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);

        char timebuf[8];
        snprintf(timebuf, sizeof(timebuf), "%02d:%02d", alarms[i].hour, alarms[i].minute);

        lv_obj_t *time_lbl = lv_label_create(info);
        lv_label_set_text(time_lbl, timebuf);
        lv_obj_set_style_text_font(time_lbl, FONT_HIGH, LV_PART_MAIN);
        lv_obj_set_style_text_color(time_lbl, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);

        char daysbuf[48];
        alarm_get_days_summary(alarms[i], daysbuf, sizeof(daysbuf));

        lv_obj_t *days_lbl = lv_label_create(info);
        lv_label_set_text(days_lbl, daysbuf);
        lv_obj_set_style_text_font(days_lbl, FONT_LOW, LV_PART_MAIN);
        lv_obj_set_style_text_color(days_lbl, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);

        lv_obj_t *actions = lv_obj_create(row);
        lv_obj_set_size(actions, 88, 40);
        lv_obj_set_style_pad_all(actions, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(actions, 0, LV_PART_MAIN);
        lv_obj_clear_flag(actions, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(actions, 8, LV_PART_MAIN);

        lv_obj_t *btn_edit = lv_btn_create(actions);
        lv_obj_set_size(btn_edit, 40, 40);
        lv_obj_set_style_bg_color(btn_edit, lv_color_hex(0x2c2c2c), LV_PART_MAIN);
        lv_obj_add_event_cb(btn_edit, alarm_edit_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *edit_icon = lv_label_create(btn_edit);
        lv_label_set_text(edit_icon, LV_SYMBOL_EDIT);
        lv_obj_center(edit_icon);

        lv_obj_t *btn_del = lv_btn_create(actions);
        lv_obj_set_size(btn_del, 40, 40);
        lv_obj_set_style_bg_color(btn_del, lv_color_hex(COLOR_DANGER), LV_PART_MAIN);
        lv_obj_add_event_cb(btn_del, alarm_delete_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *del_icon = lv_label_create(btn_del);
        lv_label_set_text(del_icon, LV_SYMBOL_TRASH);
        lv_obj_center(del_icon);
    }

    if (!any) {
        lv_obj_t *empty_lbl = lv_label_create(alarms_list_container);
        lv_label_set_text(empty_lbl, "Sem alarmes. Toca em + para criar um.");
        lv_obj_set_style_text_color(empty_lbl, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
        lv_obj_set_style_text_font(empty_lbl, FONT_MEDIUM, LV_PART_MAIN);
    }
}

static void build_page_weather(lv_obj_t *parent) {
    page_weather = lv_obj_create(parent);
    lv_obj_set_size(page_weather, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(page_weather, 0, 0);
    lv_obj_set_style_bg_color(page_weather, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(page_weather, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(page_weather, 0, LV_PART_MAIN);
    lv_obj_clear_flag(page_weather, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_weather, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_back = lv_btn_create(page_weather);
    lv_obj_set_size(btn_back, 44, 44);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_back_to_clock_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_icon = lv_label_create(btn_back);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_center(back_icon);

    lv_obj_t *weather_container = lv_obj_create(page_weather);
    lv_obj_set_size(weather_container, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_center(weather_container);
    lv_obj_set_style_bg_opa(weather_container, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(weather_container, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(weather_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(weather_container, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *label_subtitle = lv_label_create(weather_container);
    lv_label_set_text(label_subtitle, "TEMPERATURA ATUAL");
    lv_obj_set_style_text_font(label_subtitle, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_subtitle, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(label_subtitle, 10, LV_PART_MAIN);

    label_weather_temp = lv_label_create(weather_container);
    lv_label_set_text(label_weather_temp, "--°C");
    lv_obj_set_style_text_font(label_weather_temp, &ws_font_clock_90, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_weather_temp, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);

    // Localizacao atual, em texto dim, mesmo por baixo da temperatura.
    label_weather_location = lv_label_create(weather_container);
    lv_label_set_text(label_weather_location, LV_SYMBOL_GPS "  --");
    lv_obj_set_style_text_font(label_weather_location, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(label_weather_location, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_set_style_pad_top(label_weather_location, 12, LV_PART_MAIN);
}

static void build_page_news(lv_obj_t *parent) {
    page_news = lv_obj_create(parent);
    lv_obj_set_size(page_news, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(page_news, 0, 0);
    lv_obj_set_style_bg_color(page_news, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(page_news, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(page_news, 0, LV_PART_MAIN);
    lv_obj_clear_flag(page_news, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_news, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_back = lv_btn_create(page_news);
    lv_obj_set_size(btn_back, 44, 44);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_back_to_clock_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_icon = lv_label_create(btn_back);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_center(back_icon);

    lv_obj_t *title = lv_label_create(page_news);
    lv_label_set_text(title, "NOTICIAS");
    lv_obj_set_style_text_font(title, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);
}

static void build_page_alarms_list(lv_obj_t *parent) {
    page_alarms_list = lv_obj_create(parent);
    lv_obj_set_size(page_alarms_list, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(page_alarms_list, 0, 0);
    lv_obj_set_style_bg_color(page_alarms_list, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(page_alarms_list, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(page_alarms_list, 0, LV_PART_MAIN);
    lv_obj_clear_flag(page_alarms_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_alarms_list, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_back = lv_btn_create(page_alarms_list);
    lv_obj_set_size(btn_back, 44, 44);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_back_to_clock_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_icon = lv_label_create(btn_back);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_center(back_icon);

    lv_obj_t *title = lv_label_create(page_alarms_list);
    lv_label_set_text(title, "ALARMES");
    lv_obj_set_style_text_font(title, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);

    alarms_list_container = lv_obj_create(page_alarms_list);
    lv_obj_set_size(alarms_list_container, 740, 330);
    lv_obj_align(alarms_list_container, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(alarms_list_container, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarms_list_container, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(alarms_list_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(alarms_list_container, 10, LV_PART_MAIN);

    lv_obj_t *btn_add = lv_btn_create(page_alarms_list);
    lv_obj_set_size(btn_add, 64, 64);
    lv_obj_set_style_radius(btn_add, 32, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_add, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_align(btn_add, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_add_event_cb(btn_add, btn_add_alarm_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *add_icon = lv_label_create(btn_add);
    lv_label_set_text(add_icon, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_font(add_icon, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_center(add_icon);
}

static void repeat_matrix_event_cb(lv_event_t *e) {
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED)
        sync_day_matrix_visibility();
}

static void sync_day_matrix_visibility(void) {
    bool is_custom = lv_btnmatrix_has_btn_ctrl(repeat_matrix, REPEAT_CUSTOM, LV_BTNMATRIX_CTRL_CHECKED);
    if (is_custom) {
        lv_obj_clear_flag(day_matrix, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(day_matrix, LV_OBJ_FLAG_HIDDEN);
    }
}

static void btn_confirm_event_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;

    Alarm a;
    a.active = true;
    a.hour = (uint8_t)lv_roller_get_selected(hour_roller);
    a.minute = (uint8_t)lv_roller_get_selected(minute_roller);
    a.repeat = REPEAT_ONCE;
    for (int i = 0; i < 3; i++) {
        if (lv_btnmatrix_has_btn_ctrl(repeat_matrix, i, LV_BTNMATRIX_CTRL_CHECKED)) {
            a.repeat = (RepeatMode)i;
            break;
        }
    }

    lv_dropdown_get_selected_str(sound_dropdown, a.sound_file, sizeof(a.sound_file));

    for (int i = 0; i < 7; i++) {
        a.days[i] = lv_btnmatrix_has_btn_ctrl(day_matrix, i, LV_BTNMATRIX_CTRL_CHECKED);
    }

    if (editing_index >= 0) {
        alarms[editing_index] = a;
    } else {
        alarm_add(a);
    }

    show_page(PAGE_CLOCK);
}

static void btn_back_to_list_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    show_page(PAGE_ALARMS_LIST);
}

static void populate_edit_form(int index) {
    Alarm defaults;
    Alarm *src;

    if (index >= 0) {
        src = &alarms[index];
    } else {
        defaults.hour = 7;
        defaults.minute = 0;
        defaults.repeat = REPEAT_ONCE;
        snprintf(defaults.sound_file, sizeof(defaults.sound_file), "%s", SOUND_FILES[0]);
        for (int i = 0; i < 7; i++) defaults.days[i] = false;
        src = &defaults;
    }

    lv_roller_set_selected(hour_roller, src->hour, LV_ANIM_OFF);
    lv_roller_set_selected(minute_roller, src->minute, LV_ANIM_OFF);
    lv_btnmatrix_clear_btn_ctrl_all(repeat_matrix, LV_BTNMATRIX_CTRL_CHECKED);
    lv_btnmatrix_set_btn_ctrl(repeat_matrix, (uint16_t)src->repeat, LV_BTNMATRIX_CTRL_CHECKED);

    int sound_idx = 0;
    for (size_t k = 0; k < SOUND_FILES_COUNT; k++) {
        if (strcmp(src->sound_file, SOUND_FILES[k]) == 0) {
            sound_idx = k;
            break;
        }
    }
    lv_dropdown_set_selected(sound_dropdown, sound_idx);

    lv_btnmatrix_clear_btn_ctrl_all(day_matrix, LV_BTNMATRIX_CTRL_CHECKED);
    for (int i = 0; i < 7; i++) {
        if (src->days[i]) {
            lv_btnmatrix_set_btn_ctrl(day_matrix, i, LV_BTNMATRIX_CTRL_CHECKED);
        }
    }
    sync_day_matrix_visibility();
}

static void build_page_alarm_edit(lv_obj_t *parent) {
    page_alarm_edit = lv_obj_create(parent);
    lv_obj_set_size(page_alarm_edit, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(page_alarm_edit, 0, 0);
    lv_obj_set_style_bg_color(page_alarm_edit, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(page_alarm_edit, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(page_alarm_edit, 0, LV_PART_MAIN);
    lv_obj_clear_flag(page_alarm_edit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_alarm_edit, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_back = lv_btn_create(page_alarm_edit);
    lv_obj_set_size(btn_back, 44, 44);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_back_to_list_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back_icon = lv_label_create(btn_back);
    lv_label_set_text(back_icon, LV_SYMBOL_LEFT);
    lv_obj_center(back_icon);

    static char hour_opts[24 * 3 + 1] = "";
    static char min_opts[60 * 3 + 1] = "";

    if (hour_opts[0] == '\0') {
        for (int i = 0; i < 24; i++) {
            char tmp[4];
            snprintf(tmp, sizeof(tmp), "%02d", i);
            strcat(hour_opts, tmp);
            if (i < 23) strcat(hour_opts, "\n");
        }
        for (int i = 0; i < 60; i++) {
            char tmp[4];
            snprintf(tmp, sizeof(tmp), "%02d", i);
            strcat(min_opts, tmp);
            if (i < 59) strcat(min_opts, "\n");
        }
    }

    lv_obj_t *roller_row = lv_obj_create(page_alarm_edit);
    lv_obj_set_size(roller_row, 280, 110);
    lv_obj_align(roller_row, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_style_bg_opa(roller_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(roller_row, 0, LV_PART_MAIN);
    lv_obj_clear_flag(roller_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(roller_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(roller_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(roller_row, 10, LV_PART_MAIN);

    hour_roller = lv_roller_create(roller_row);
    lv_roller_set_options(hour_roller, hour_opts, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(hour_roller, 3);
    lv_obj_set_style_text_font(hour_roller, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_bg_color(hour_roller, lv_color_hex(COLOR_ACCENT), LV_PART_SELECTED);

    lv_obj_t *colon = lv_label_create(roller_row);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_font(colon, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(colon, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);

    minute_roller = lv_roller_create(roller_row);
    lv_roller_set_options(minute_roller, min_opts, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(minute_roller, 3);
    lv_obj_set_style_text_font(minute_roller, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_bg_color(minute_roller, lv_color_hex(COLOR_ACCENT), LV_PART_SELECTED);

    static const char *repeat_map[] = {"Uma vez", "Diariamente", "Dias", ""};
    repeat_matrix = lv_btnmatrix_create(page_alarm_edit);
    lv_btnmatrix_set_map(repeat_matrix, repeat_map);
    lv_btnmatrix_set_btn_ctrl_all(repeat_matrix, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_btnmatrix_set_one_checked(repeat_matrix, true);
    lv_obj_set_size(repeat_matrix, 600, 65);
    lv_obj_align(repeat_matrix, LV_ALIGN_TOP_MID, 0, 125);
    lv_obj_set_style_bg_opa(repeat_matrix, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(repeat_matrix, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(repeat_matrix, lv_color_hex(COLOR_BG_ITEM), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(repeat_matrix, lv_color_hex(COLOR_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(repeat_matrix, lv_color_hex(COLOR_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_font(repeat_matrix, FONT_LOW, LV_PART_ITEMS);
    lv_obj_add_event_cb(repeat_matrix, repeat_matrix_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    static const char *day_map[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab", ""};
    day_matrix = lv_btnmatrix_create(page_alarm_edit);
    lv_btnmatrix_set_map(day_matrix, day_map);
    lv_btnmatrix_set_btn_ctrl_all(day_matrix, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_obj_set_size(day_matrix, 730, 60);
    lv_obj_align(day_matrix, LV_ALIGN_TOP_MID, 0, 198);
    lv_obj_set_style_bg_opa(day_matrix, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(day_matrix, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(day_matrix, lv_color_hex(COLOR_BG_ITEM), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(day_matrix, lv_color_hex(COLOR_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(day_matrix, lv_color_hex(COLOR_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_font(day_matrix, FONT_LOW, LV_PART_ITEMS);
    lv_obj_set_style_pad_gap(day_matrix, 6, LV_PART_MAIN);

    lv_obj_t *sound_lbl = lv_label_create(page_alarm_edit);
    lv_label_set_text(sound_lbl, "SOM DO ALARME");
    lv_obj_set_style_text_font(sound_lbl, FONT_LOW, LV_PART_MAIN);
    lv_obj_set_style_text_color(sound_lbl, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_align(sound_lbl, LV_ALIGN_TOP_MID, 0, 270);

    sound_dropdown = lv_dropdown_create(page_alarm_edit);
    static char options_buf[256] = "";
    if (options_buf[0] == '\0') {
        for (size_t i = 0; i < SOUND_FILES_COUNT; i++) {
            strcat(options_buf, SOUND_FILES[i]);
            if (i < SOUND_FILES_COUNT - 1) strcat(options_buf, "\n");
        }
    }
    lv_dropdown_set_options(sound_dropdown, options_buf);
    lv_obj_set_size(sound_dropdown, 450, 48);
    lv_obj_align(sound_dropdown, LV_ALIGN_TOP_MID, 0, 292);
    lv_obj_set_style_bg_color(sound_dropdown, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_set_style_border_width(sound_dropdown, 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(sound_dropdown, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(sound_dropdown, FONT_MEDIUM, LV_PART_MAIN);

    lv_obj_t *list = lv_dropdown_get_list(sound_dropdown);
    lv_obj_set_style_bg_color(list, lv_color_hex(COLOR_BG_PANEL), LV_PART_MAIN);
    lv_obj_set_style_text_color(list, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(list, FONT_MEDIUM, LV_PART_MAIN);

    lv_obj_t *btn_confirm = lv_btn_create(page_alarm_edit);
    lv_obj_set_size(btn_confirm, 140, 48);
    lv_obj_align(btn_confirm, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_bg_color(btn_confirm, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_radius(btn_confirm, 10, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_confirm, btn_confirm_event_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *confirm_icon = lv_label_create(btn_confirm);
    lv_label_set_text(confirm_icon, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(confirm_icon, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_center(confirm_icon);
}

static void build_alarm_overlay(lv_obj_t *parent) {
    alarm_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(alarm_overlay, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(alarm_overlay, 0, 0);
    lv_obj_set_style_bg_color(alarm_overlay, lv_color_hex(0x08090b), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(alarm_overlay, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarm_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(alarm_overlay, 0, LV_PART_MAIN);
    lv_obj_clear_flag(alarm_overlay, LV_OBJ_FLAG_SCROLLABLE);

    alarm_overlay_panel = lv_obj_create(alarm_overlay);
    lv_obj_set_size(alarm_overlay_panel, 560, 330);
    lv_obj_align(alarm_overlay_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(alarm_overlay_panel, lv_color_hex(COLOR_BG_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(alarm_overlay_panel, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarm_overlay_panel, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(alarm_overlay_panel, 20, LV_PART_MAIN);
    lv_obj_clear_flag(alarm_overlay_panel, LV_OBJ_FLAG_SCROLLABLE);

    alarm_overlay_title = lv_label_create(alarm_overlay_panel);
    lv_label_set_text(alarm_overlay_title, "ALARME");
    lv_obj_set_style_text_font(alarm_overlay_title, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(alarm_overlay_title, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_align(alarm_overlay_title, LV_ALIGN_TOP_MID, 0, 28);

    alarm_overlay_time = lv_label_create(alarm_overlay_panel);
    lv_label_set_text(alarm_overlay_time, "--:--");
    lv_obj_set_style_text_font(alarm_overlay_time, FONT_HIGH, LV_PART_MAIN);
    lv_obj_set_style_text_color(alarm_overlay_time, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(alarm_overlay_time, LV_ALIGN_TOP_MID, 0, 75);

    alarm_overlay_sound = lv_label_create(alarm_overlay_panel);
    lv_label_set_text(alarm_overlay_sound, "");
    lv_obj_set_style_text_font(alarm_overlay_sound, FONT_LOW, LV_PART_MAIN);
    lv_obj_set_style_text_color(alarm_overlay_sound, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_align(alarm_overlay_sound, LV_ALIGN_TOP_MID, 0, 135);

    alarm_btn_mute = lv_btn_create(alarm_overlay_panel);
    lv_obj_set_size(alarm_btn_mute, 110, 60);
    lv_obj_align(alarm_btn_mute, LV_ALIGN_BOTTOM_LEFT, 55, -35);
    lv_obj_set_style_bg_color(alarm_btn_mute, lv_color_hex(COLOR_BG_ITEM), LV_PART_MAIN);
    lv_obj_set_style_radius(alarm_btn_mute, 12, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarm_btn_mute, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(alarm_btn_mute, alarm_btn_mute_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *mute_icon = lv_label_create(alarm_btn_mute);
    lv_label_set_text(mute_icon, LV_SYMBOL_MUTE);
    lv_obj_set_style_text_font(mute_icon, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(mute_icon, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_center(mute_icon);

    alarm_btn_snooze = lv_btn_create(alarm_overlay_panel);
    lv_obj_set_size(alarm_btn_snooze, 180, 60);
    lv_obj_align(alarm_btn_snooze, LV_ALIGN_BOTTOM_MID, 0, -35);
    lv_obj_set_style_bg_color(alarm_btn_snooze, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_radius(alarm_btn_snooze, 12, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarm_btn_snooze, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(alarm_btn_snooze, alarm_btn_snooze_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *snooze_label = lv_label_create(alarm_btn_snooze);
    lv_label_set_text(snooze_label, "+10 MIN");
    lv_obj_set_style_text_font(snooze_label, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(snooze_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_center(snooze_label);

    alarm_btn_stop = lv_btn_create(alarm_overlay_panel);
    lv_obj_set_size(alarm_btn_stop, 90, 60);
    lv_obj_align(alarm_btn_stop, LV_ALIGN_BOTTOM_RIGHT, -55, -35);
    lv_obj_set_style_bg_color(alarm_btn_stop, lv_color_hex(COLOR_DANGER), LV_PART_MAIN);
    lv_obj_set_style_radius(alarm_btn_stop, 12, LV_PART_MAIN);
    lv_obj_set_style_border_width(alarm_btn_stop, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(alarm_btn_stop, alarm_btn_stop_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *stop_icon = lv_label_create(alarm_btn_stop);
    lv_label_set_text(stop_icon, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_font(stop_icon, FONT_MEDIUM, LV_PART_MAIN);
    lv_obj_set_style_text_color(stop_icon, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_center(stop_icon);

    lv_obj_add_flag(alarm_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(alarm_overlay);
}

static void show_alarm_overlay(int alarm_index) {
    if (alarm_index < 0 || alarm_index >= MAX_ALARMS) return;

    char timebuf[8];
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d", alarms[alarm_index].hour, alarms[alarm_index].minute);

    lv_label_set_text(alarm_overlay_time, timebuf);
    lv_label_set_text(alarm_overlay_sound, alarms[alarm_index].sound_file);

    lv_obj_clear_flag(alarm_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(alarm_overlay);
    lv_obj_invalidate(alarm_overlay);
}

static void hide_alarm_overlay(void) {
    lv_obj_add_flag(alarm_overlay, LV_OBJ_FLAG_HIDDEN);
}

static void alarm_btn_stop_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_alarm_overlay();
    alarm_state = ALARM_IDLE;
    ringing_alarm_index = -1;
    snooze_active = false;

    if (audio_playing) {
        audio_file.close();
        audio_playing = false;
    }
}

static void alarm_btn_snooze_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    hide_alarm_overlay();
    alarm_state = ALARM_IDLE;
    snooze_active = true;
    snooze_due_millis = millis() + (10UL * 60UL * 1000UL);

    if (audio_playing) {
        audio_file.close();
        audio_playing = false;
    }
}

static void alarm_btn_mute_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (audio_playing) {
        audio_file.close();
        audio_playing = false;
    }
}

static void show_page(AppPage p)
{
    lv_obj_add_flag(page_clock, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(page_alarms_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(page_alarm_edit, LV_OBJ_FLAG_HIDDEN);
    if (page_weather != NULL) lv_obj_add_flag(page_weather, LV_OBJ_FLAG_HIDDEN);
    if (page_news != NULL) lv_obj_add_flag(page_news, LV_OBJ_FLAG_HIDDEN);

    switch (p) {
        case PAGE_CLOCK:
            lv_obj_clear_flag(page_clock, LV_OBJ_FLAG_HIDDEN);
            break;
        case PAGE_ALARMS_LIST:
            lv_obj_clear_flag(page_alarms_list, LV_OBJ_FLAG_HIDDEN);
            refresh_alarms_list();
            break;
        case PAGE_ALARM_EDIT:
            lv_obj_clear_flag(page_alarm_edit, LV_OBJ_FLAG_HIDDEN);
            break;
        case PAGE_WEATHER:
            if (page_weather != NULL) lv_obj_clear_flag(page_weather, LV_OBJ_FLAG_HIDDEN);
            topbar_update();
            break;
        case PAGE_NEWS:
            if (page_news != NULL) lv_obj_clear_flag(page_news, LV_OBJ_FLAG_HIDDEN);
            break;
    }
}

// Aplica ao PCF85063A a hora obtida por NTP.  Corre na tarefa do LVGL para
// que todos os acessos I2C ao RTC venham do mesmo sitio.
static void apply_pending_ntp_time(void)
{
    if (!ntp_pending) return;

    datetime_t t;
    portENTER_CRITICAL(&ntp_mux);
    t = ntp_pending_dt;
    ntp_pending = false;
    portEXIT_CRITICAL(&ntp_mux);

    PCF85063A_Set_All(t);
    rtc_synced = true;
    Serial.printf("RTC acertado por NTP: %04d-%02d-%02d %02d:%02d:%02d\n",
                  t.year, t.month, t.day, t.hour, t.min, t.sec);
}

static void update_clock(lv_timer_t *timer)
{
    (void)timer;
    apply_pending_ntp_time();

    datetime_t now;
    PCF85063A_Read_now(&now);
    ui_hour_cache = (uint8_t)now.hour;

    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", now.hour, now.min, now.sec);
    lv_label_set_text(label_time, buf);

    char datebuf[16];
    snprintf(datebuf, sizeof(datebuf), "%02d / %02d / %04d", now.day, now.month, now.year);
    lv_label_set_text(label_date, datebuf);

    const char *greeting = (now.hour < 12) ? "BOM DIA" : (now.hour < 20) ? "BOA TARDE" : "BOA NOITE";
    lv_label_set_text(label_greeting, greeting);

    topbar_update();
    check_alarms(now);
}

static void set_backlight(uint8_t brightness)
{
    if (brightness > 100) brightness = 100;
    uint8_t duty = 100 - brightness;
    IO_EXTENSION_Pwm_Output(duty);
}

static void dim_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    uint32_t inactive = lv_disp_get_inactive_time(NULL);

    if (!screen_dimmed && inactive >= DIM_TIMEOUT_MS) {
        set_backlight(DIM_BRIGHTNESS);
        screen_dimmed = true;
    }
    if (screen_dimmed && inactive < DIM_TIMEOUT_MS) {
        set_backlight(FULL_BRIGHTNESS);
        screen_dimmed = false;
    }
}

static void audio_service(void)
{
    if (!audio_playing) return;

    if (audio_data_remaining == 0) {
        audio_file.close();
        audio_playing = false;
        return;
    }

    uint8_t chunk[2048];
    size_t to_read = (audio_data_remaining < sizeof(chunk)) ? audio_data_remaining : sizeof(chunk);

    size_t actually_read = audio_file.read(chunk, to_read);
    if (actually_read == 0) {
        audio_file.close();
        audio_playing = false;
        return;
    }

    size_t bytes_written = 0;
    esp_err_t ret = speaker_i2s_write(chunk, actually_read, &bytes_written, pdMS_TO_TICKS(100));

    if (ret != ESP_OK) {
        audio_file.close();
        audio_playing = false;
        return;
    }

    audio_data_remaining -= actually_read;
}

// ================= TASK OPENWEATHER =================
// A consulta é feita imediatamente no arranque e, depois, de 15 em 15 min.
// O Wi-Fi permanece em modo estação: desligá-lo a cada consulta tornava a
// reconexão lenta e era a principal razão para o tempo nunca atualizar.

static bool connect_wifi(void)
{
    if (WiFi.status() == WL_CONNECTED) return true;

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    Serial.printf("A ligar ao Wi-Fi '%s'", WIFI_SSID);

    const uint32_t started_at = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started_at < WIFI_CONNECT_TIMEOUT_MS) {
        Serial.print('.');
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    Serial.println();

    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("Wi-Fi falhou. Estado: %d\n", WiFi.status());
        return false;
    }

    Serial.printf("Wi-Fi ligado. IP: %s, RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
}

// Pede a hora por NTP e deixa-a pronta para a tarefa do LVGL escrever no RTC.
// Devolve true quando obteve uma data plausivel.
static bool ntp_sync_rtc(void)
{
    if (WiFi.status() != WL_CONNECTED) return false;

    // configTzTime trata do fuso e do horario de verao automaticamente.
    configTzTime(TZ_PORTUGAL, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);

    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, NTP_WAIT_MS)) {
        Serial.println("NTP: sem resposta dentro do tempo limite.");
        return false;
    }
    if (timeinfo.tm_year + 1900 < 2024) {
        Serial.println("NTP: data devolvida invalida, ignorada.");
        return false;
    }

    datetime_t t;
    t.year  = (int16_t)(timeinfo.tm_year + 1900);
    t.month = (int8_t)(timeinfo.tm_mon + 1);
    t.day   = (int8_t)timeinfo.tm_mday;
    t.dotw  = (int8_t)timeinfo.tm_wday;   // 0 = domingo, igual ao PCF85063A
    t.hour  = (int8_t)timeinfo.tm_hour;
    t.min   = (int8_t)timeinfo.tm_min;
    t.sec   = (int8_t)timeinfo.tm_sec;

    portENTER_CRITICAL(&ntp_mux);
    ntp_pending_dt = t;
    ntp_pending = true;
    portEXIT_CRITICAL(&ntp_mux);

    Serial.printf("NTP: %04d-%02d-%02d %02d:%02d:%02d (a aguardar escrita no RTC)\n",
                  t.year, t.month, t.day, t.hour, t.min, t.sec);
    return true;
}

void weather_task(void *pvParameters)
{
    (void)pvParameters;
    uint32_t last_ntp_sync_ms = 0;
    bool ntp_ever_synced = false;

    if (!wifi_credentials_configured()) {
        Serial.println("Wi-Fi desativado: preenche WIFI_SSID e WIFI_PASS (sem rede nao ha NTP nem meteorologia).");
    } else if (!weather_credentials_configured()) {
        Serial.println("Meteorologia desativada: preenche OPENWEATHER_API_KEY (o RTC continua a ser acertado por NTP).");
    }

    for (;;) {
        if (!wifi_credentials_configured() || !connect_wifi()) {
            weather_publish(0.0f, NULL, false, NULL);
            vTaskDelay(pdMS_TO_TICKS(WEATHER_UPDATE_INTERVAL_MS));
            continue;
        }

        // ---- 1) Acerto do RTC por NTP: no arranque e depois de 6 em 6 horas ----
        if (!ntp_ever_synced || (millis() - last_ntp_sync_ms) >= NTP_RESYNC_INTERVAL_MS) {
            if (ntp_sync_rtc()) {
                ntp_ever_synced = true;
                last_ntp_sync_ms = millis();
            }
        }

        // ---- 2) Meteorologia (so se houver chave da OpenWeather) ----
        if (!weather_credentials_configured()) {
            weather_publish(0.0f, NULL, false, NULL);
            vTaskDelay(pdMS_TO_TICKS(WEATHER_UPDATE_INTERVAL_MS));
            continue;
        }

        HTTPClient http;
        WiFiClientSecure secure_client;
        // A chave da API nao deve circular em HTTP.  A validacao do certificado
        // continua desativada para nao partir o arranque enquanto a primeira
        // sincronizacao NTP nao acontece; com o RTC ja acertado (rtc_synced)
        // podes trocar isto por setCACert().
        secure_client.setInsecure();
        const String url = String("https://api.openweathermap.org/data/2.5/weather?q=") +
                           OPENWEATHER_CITY + "," + OPENWEATHER_COUNTRY +
                           "&appid=" + OPENWEATHER_API_KEY + "&units=metric&lang=pt";

        http.setConnectTimeout(10000);
        http.setTimeout(10000);
        // HTTP_CODE_NOT_CONNECTED nao existe em todas as versoes do core ESP32.
        const int http_code = http.begin(secure_client, url) ? http.GET() : -1;

        if (http_code == HTTP_CODE_OK) {
            JsonDocument doc;
            const DeserializationError json_error = deserializeJson(doc, http.getStream());

            if (!json_error && doc["main"]["temp"].is<float>() &&
                doc["weather"][0]["id"].is<int>()) {
                const float temperature = doc["main"]["temp"].as<float>();
                const int weather_id = doc["weather"][0]["id"].as<int>();
                const char *owm_icon = doc["weather"][0]["icon"] | "";

                // A resposta ja traz o estado dia/noite; a hora em cache
                // (ui_hour_cache) serve so de salvaguarda, evitando tocar no
                // barramento I2C a partir desta tarefa.
                const bool is_night = strlen(owm_icon) >= 3 ?
                                      owm_icon[strlen(owm_icon) - 1] == 'n' :
                                      (ui_hour_cache < 7 || ui_hour_cache >= 20);
                const char *icon = weather_icon_for(weather_id, is_night);

                // Localizacao atual tal como a OpenWeather a devolve
                // (ex.: "Vila Franca de Xira" + "PT").
                const char *city = doc["name"] | "";
                const char *country = doc["sys"]["country"] | "";
                char location[WEATHER_LOCATION_MAX] = "";
                if (city[0] != '\0' && country[0] != '\0') {
                    snprintf(location, sizeof(location), "%s, %s", city, country);
                } else if (city[0] != '\0') {
                    snprintf(location, sizeof(location), "%s", city);
                }

                weather_publish(temperature, icon, true, location[0] ? location : NULL);
                Serial.printf("Tempo atualizado: %.1f C, OWM %d, noite=%d, local=%s\n",
                              temperature, weather_id, (int)is_night,
                              location[0] ? location : "(config)");
            } else {
                Serial.printf("Resposta OpenWeather invalida: %s\n", json_error.c_str());
                weather_publish(0.0f, NULL, false, NULL);
            }
        } else {
            Serial.printf("OpenWeather respondeu HTTP %d\n", http_code);
            weather_publish(0.0f, NULL, false, NULL);
        }
        http.end();

        vTaskDelay(pdMS_TO_TICKS(WEATHER_UPDATE_INTERVAL_MS));
    }
}

// ================= SETUP / LOOP =================

void setup()
{
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);
    delay(500);

    Serial.println("--- A Iniciar Despertador LVGL ---");

    // Nome da localidade a mostrar enquanto nao chega a resposta da API.
    build_fallback_location();

    DEV_I2C_Init();
    IO_EXTENSION_Init();
    IO_EXTENSION_Output(IO_EXTENSION_IO_4, 1);

    esp_err_t sd_ret = sd_mmc_init();
    Serial.printf("SD init: 0x%X\n", sd_ret);

    PCF85063A_Init();

    esp_err_t audio_ret = codec_init();
    if (audio_ret == ESP_OK) {
        speaker_codec_volume_set(80, NULL);
    }

    esp_lcd_touch_handle_t tp_handle = touch_gt911_init(DEV_I2C_Get_Bus_Device());
    esp_lcd_panel_handle_t panel_handle = waveshare_esp32_s3_rgb_lcd_init();

    if (panel_handle == NULL) {
        Serial.println("ERRO CRITICO: Ecre nao inicializado (panel_handle = NULL).");
        return;
    }

    waveshare_rgb_lcd_bl_on();
    set_backlight(FULL_BRIGHTNESS);

    esp_err_t lvgl_err = lvgl_port_init(panel_handle, tp_handle);
    if (lvgl_err != ESP_OK) {
        Serial.printf("ERRO CRITICO: Falha em lvgl_port_init: 0x%X\n", lvgl_err);
        return;
    }

    // Os ícones (meteorologia, silenciar, alarmes) já vêm embutidos na flash
    // via icons.cpp/icons_lvgl.cpp, por isso já não é preciso montar a
    // drive "S:" do LVGL nem descodificar PNG a partir do cartão SD para os
    // mostrar. O cartão continua a ser usado normalmente (via SD_MMC) para
    // os ficheiros de som dos alarmes.

    if (lvgl_port_lock(-1)) {
        lv_obj_t *scr = lv_scr_act();
        lv_obj_set_style_bg_color(scr, lv_color_hex(COLOR_BG), LV_PART_MAIN);

        build_page_clock(scr);
        build_page_alarms_list(scr);
        build_page_alarm_edit(scr);
        build_page_weather(scr);
        build_page_news(scr);

        topbar_create(scr);
        build_alarm_overlay(scr);

        show_page(PAGE_CLOCK);

        lv_timer_create(update_clock, 1000, NULL);
        lv_timer_create(dim_timer_cb, 200, NULL);

        lvgl_port_unlock();
    }

    Serial.println("--- UI e LVGL Carregados com Sucesso ---");

    xTaskCreatePinnedToCore(
        [](void *pvParameters) {
            for (;;) {
                audio_service();
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        },
        "AudioTask",
        4096,
        NULL,
        2,
        NULL,
        0
    );

    // Arranca a Task que irá gerir exclusivamente o OpenWeather (No Core 1)
    xTaskCreatePinnedToCore(
        weather_task,
        "WeatherTask",
        8192,  // Tamanho superior devido ao JSON e HTTP Client
        NULL,
        1,
        NULL,
        1
    );
}

void loop()
{
    delay(5);
}
