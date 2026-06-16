/**
 * @file pool_client.c
 * @brief HTTP-Client für die Pool-Steuerung (Tasmota NeoPool gateway on the LAN)
 *
 * Strategie:
 *   – Beim ersten erfolgreichen Abruf wird der funktionierende Endpunkt
 *     gespeichert, alle weiteren Polls gehen direkt dorthin.
 *   – JSON-Parser sucht flexibel nach bekannten Schlüsseln verschiedener
 *     Pool-Systeme (Bayrol Connect, Vimarex, Tasmota/Berry, ESPHome,
 *     generisches REST).
 *   – Nicht gefundene Werte bleiben NAN (nicht 0), damit das UI
 *     "nicht verfügbar" korrekt darstellt.
 */

#include "pool_client.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>       /* NAN, isnan() */
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "cJSON.h"      /* ESP-IDF-eigene cJSON-Implementierung */

static const char *TAG = "pool_client";

/* ── Interne Zustandsvariablen ──────────────────────────────────── */
static pool_data_t          s_data        = {0};
static SemaphoreHandle_t    s_mutex       = NULL;
static char                 s_host[64]    = POOL_HOST;
static uint16_t             s_port        = POOL_PORT;
static char                 s_endpoint[64]= "";  /* "" = noch kein bekannter EP */
static bool                 s_ep_found    = false;

/* Antwortpuffer — in PSRAM (EXT_RAM_BSS_ATTR), da 8KB sonst internes SRAM belegt
 * und den WiFi-Task-Stack verdrängt (BSS-Layout-Kollision bei 0x4ff26000). */
static EXT_RAM_BSS_ATTR char  s_buf[POOL_BUF_SIZE];

/* ── HTML-Parser (Bayrol PoolManager) ──────────────────────────── */
/**
 * Parst die HTML-Tabelle des Bayrol PoolManagers:
 *   <tr><td>KEY</td><td>VALUE UNIT</td></tr>
 * Bekannte Keys: Temperature, pH, ORP, Chlorine concentration, Conductivity
 */
static void parse_html(const char *html, pool_data_t *out)
{
    const char *p = html;
    while ((p = strstr(p, "<tr")) != NULL) {
        p += 3;  /* skip "<tr" */

        /* erstes <td> in dieser Zeile — aber nicht über nächstes <tr> hinaus */
        const char *td1      = strstr(p, "<td");
        const char *next_tr  = strstr(p, "<tr");
        if (!td1 || (next_tr && td1 > next_tr)) continue;

        /* Key: Inhalt zwischen > und </td> — toleriert Attribute auf <td> */
        const char *gt1 = strchr(td1, '>');
        if (!gt1) continue;
        const char *key_end = strstr(gt1 + 1, "</td>");
        if (!key_end) continue;
        int klen = (int)(key_end - gt1 - 1);
        if (klen <= 0 || klen > 63) continue;
        char key[64] = {0};
        memcpy(key, gt1 + 1, klen);

        /* zweites <td> (Wert) */
        const char *td2 = strstr(key_end + 5, "<td");
        if (!td2) continue;
        const char *gt2 = strchr(td2, '>');
        if (!gt2) continue;
        const char *val_end = strstr(gt2 + 1, "</td>");
        if (!val_end) continue;
        int vlen = (int)(val_end - gt2 - 1);
        if (vlen <= 0 || vlen > 63) { p = val_end; continue; }
        char val_raw[64] = {0};
        memcpy(val_raw, gt2 + 1, vlen);

        p = val_end + 5;

        /* "not available" → überspringen */
        if (strstr(val_raw, "not available")) continue;

        /* Numerischen Wert extrahieren: alles ab Leerzeichen oder & abschneiden */
        char val_num[32] = {0};
        int ci = 0;
        for (int i = 0; i < (int)strlen(val_raw) && ci < 31; i++) {
            char c = val_raw[i];
            if (c == ' ' || c == '&') break;
            val_num[ci++] = c;
        }
        float fval = strtof(val_num, NULL);

        /* Key → Struct-Feld */
        if      (strcasecmp(key, "Temperature")  == 0) { out->water_temp = fval; out->valid = true; }
        else if (strcasecmp(key, "pH")            == 0) { out->ph         = fval; out->valid = true; }
        else if (strcasecmp(key, "ORP")           == 0) {
            /* Bayrol-Bug: Gerät sendet 7.94 statt 794 mV */
            if (fval > 0.0f && fval < 25.0f) fval *= 100.0f;
            out->orp = fval;
        }
        else if (strstr(key,     "Chlorine")      != NULL) { out->chlorine_free = fval; }
        else if (strcasecmp(key, "Conductivity")  == 0) { out->conductivity = fval; }
    }

    if (out->valid) {
        ESP_LOGI(TAG, "Pool HTML geparst: T=%.1f°C pH=%.2f ORP=%.1f mV",
                 out->water_temp, out->ph, out->orp);
    } else {
        ESP_LOGW(TAG, "Pool HTML: kein bekannter Key (Snippet: %.120s)", html);
    }
}

/* ── JSON-Helfer ────────────────────────────────────────────────── */

/**
 * Sucht in einem cJSON-Objekt nach einem Float-Wert unter mehreren
 * möglichen Schlüsselnamen (case-insensitive, flach + eine Ebene tief).
 */
static float json_find_float(const cJSON *root, const char **keys, int nkeys)
{
    if (!root) return NAN;

    for (int k = 0; k < nkeys; k++) {
        /* Direkt im Root */
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root, keys[k]);
        if (!item) {
            /* Groß/Kleinschreibung ignorieren */
            item = cJSON_GetObjectItem((cJSON *)root, keys[k]);
        }
        if (item && cJSON_IsNumber(item)) return (float)item->valuedouble;

        /* Eine Ebene tiefer (z.B. {"pool":{"temp":24.5}}) */
        cJSON *child = NULL;
        cJSON_ArrayForEach(child, (cJSON *)root) {
            if (cJSON_IsObject(child)) {
                cJSON *nested = cJSON_GetObjectItem(child, keys[k]);
                if (nested && cJSON_IsNumber(nested))
                    return (float)nested->valuedouble;
            }
        }
    }
    return NAN;
}

static bool json_find_bool(const cJSON *root, const char **keys, int nkeys)
{
    if (!root) return false;
    for (int k = 0; k < nkeys; k++) {
        cJSON *item = cJSON_GetObjectItem((cJSON *)root, keys[k]);
        if (!item) continue;
        if (cJSON_IsBool(item))   return cJSON_IsTrue(item);
        if (cJSON_IsNumber(item)) return item->valuedouble > 0.5;
        if (cJSON_IsString(item)) {
            const char *s = item->valuestring;
            return (strcmp(s,"1")==0 || strcmp(s,"true")==0 ||
                    strcmp(s,"on")==0 || strcmp(s,"ON")==0   ||
                    strcmp(s,"active")==0);
        }
    }
    return false;
}

/* ── Tasmota NeoPool Parser ─────────────────────────────────────── */
/**
 * Parst StatusSNS.NeoPool aus einer Tasmota Status-10-Antwort.
 * Tasmota NeoPool liefert korrekte mV-Werte (kein Skalierungs-Bug).
 *
 * Bekannte NeoPool JSON-Struktur:
 *   Temperature        float    Wassertemperatur °C
 *   pH.Value           float    pH-Wert
 *   Redox.Value        float    Redox-Potential mV (korrekt, kein ×100)
 *   Hydrolysis.Value   float    Elektrolyse % (>0 = aktiv)
 *   Pump.State         int      1=EIN, 0=AUS
 *   Filter.Mode        int      1=Auto, 2=Manual, ...
 */
static void parse_neopool(const cJSON *np, pool_data_t *out)
{
    /* Wassertemperatur (direkt im NeoPool-Objekt) */
    cJSON *t_item = cJSON_GetObjectItem((cJSON *)np, "Temperature");
    if (t_item && cJSON_IsNumber(t_item)) {
        float t = (float)t_item->valuedouble;
        if (t > 0.0f && t < 50.0f) { out->water_temp = t; out->valid = true; }
    }

    /* pH: nested Objekt { "Value": 7.2, ... } */
    cJSON *ph_obj = cJSON_GetObjectItem((cJSON *)np, "pH");
    if (ph_obj && cJSON_IsObject(ph_obj)) {
        cJSON *ph_val = cJSON_GetObjectItem(ph_obj, "Value");
        if (ph_val && cJSON_IsNumber(ph_val)) {
            float ph = (float)ph_val->valuedouble;
            if (ph > 0.0f && ph < 14.0f) { out->ph = ph; out->valid = true; }
        }
    }

    /* Redox: nested Objekt { "Value": 710, ... } — Tasmota liefert echte mV */
    cJSON *rx_obj = cJSON_GetObjectItem((cJSON *)np, "Redox");
    if (rx_obj && cJSON_IsObject(rx_obj)) {
        cJSON *rx_val = cJSON_GetObjectItem(rx_obj, "Value");
        if (rx_val && cJSON_IsNumber(rx_val)) {
            out->orp = (float)rx_val->valuedouble;
            out->valid = true;
        }
    }

    /* Hydrolysis (Elektrolyse/Salzelektrolyse): { "Value": 50, ... } */
    cJSON *hy_obj = cJSON_GetObjectItem((cJSON *)np, "Hydrolysis");
    if (hy_obj && cJSON_IsObject(hy_obj)) {
        cJSON *hy_val = cJSON_GetObjectItem(hy_obj, "Value");
        if (hy_val && cJSON_IsNumber(hy_val))
            out->electrolysis_active = (hy_val->valuedouble > 0.0);
    }

    /* Pump: { "State": 1, ... } */
    cJSON *pump_obj = cJSON_GetObjectItem((cJSON *)np, "Pump");
    if (pump_obj && cJSON_IsObject(pump_obj)) {
        cJSON *state = cJSON_GetObjectItem(pump_obj, "State");
        if (state && cJSON_IsNumber(state))
            out->pump_active = ((int)state->valuedouble != 0);
    }

    ESP_LOGI(TAG, "NeoPool: T=%.1f pH=%.2f Redox=%.0f pump=%d elec=%d",
             out->water_temp, out->ph, out->orp,
             out->pump_active, out->electrolysis_active);
}

/* ── JSON-Parsen ────────────────────────────────────────────────── */
static void parse_json(const char *json_str, pool_data_t *out)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "Kein valides JSON — Antwort (500 Bytes): %.500s", json_str);
        return;
    }

    /* Tasmota Status-10-Antwort erkennen: StatusSNS.NeoPool */
    cJSON *sns = cJSON_GetObjectItem(root, "StatusSNS");
    if (sns) {
        cJSON *np = cJSON_GetObjectItem(sns, "NeoPool");
        if (np) {
            parse_neopool(np, out);
            cJSON_Delete(root);
            return;
        }
    }
    /* Tasmota: direktes NeoPool-Objekt (z.B. cmnd=NeoPool Json) */
    cJSON *np_direct = cJSON_GetObjectItem(root, "NeoPool");
    if (np_direct) {
        parse_neopool(np_direct, out);
        cJSON_Delete(root);
        return;
    }

    /* Fallback: generischer Flat-JSON-Parser (Bayrol, ESPHome, etc.) */

    /* Wassertemperatur
     * Bayrol-Geräte nutzen "Temperature" (capital T), daher zuerst gelistet */
    const char *temp_keys[] = {
        "Temperature","temperature","temp","water_temp","water_temperature",
        "wassertemperatur","Temp","T","t","wtemp","pool_temp"
    };
    float t = json_find_float(root, temp_keys, 11);
    if (!isnan(t) && t > 0.0f && t < 50.0f) { out->water_temp = t; out->valid = true; }

    /* Lufttemperatur */
    const char *atemp_keys[] = {
        "air_temp","air_temperature","lufttemperatur","ambient","Air Temperature"
    };
    float at = json_find_float(root, atemp_keys, 5);
    if (!isnan(at) && at > -20.0f && at < 60.0f) out->air_temp = at;

    /* pH */
    const char *ph_keys[] = {"pH","ph","ph_value","PH","phValue","pool_ph","Ph"};
    float ph = json_find_float(root, ph_keys, 7);
    if (!isnan(ph) && ph > 0.0f && ph < 14.0f) { out->ph = ph; out->valid = true; }

    /* Redox / ORP */
    const char *orp_keys[] = {"ORP","orp","Redox","redox","mV","mv","oxidation","Rx","rx"};
    float orp = json_find_float(root, orp_keys, 9);
    if (!isnan(orp)) {
        /* Bayrol HTML-Bug: Gerät sendet 8.06 statt 806 mV — nur bei flat JSON anwenden */
        if (orp > 0.0f && orp < 25.0f) {
            ESP_LOGW(TAG, "ORP-Skalierung: %.2f → %.0f mV (×100)", orp, orp * 100.0f);
            orp *= 100.0f;
        }
        out->orp = orp;
        out->valid = true;
    }

    /* Freies Chlor */
    const char *cl_keys[] = {
        "Chlorine concentration","chlorine_concentration","Chlorine",
        "chlorine","chlor","free_chlorine","cl","Cl","chlorine_free","fCl"
    };
    float cl = json_find_float(root, cl_keys, 10);
    if (!isnan(cl) && cl >= 0.0f && cl < 20.0f) out->chlorine_free = cl;

    /* Gesamtchlor */
    const char *tcl_keys[] = {
        "Total chlorine","total_chlorine","chlorine_total","tCl","totalCl"
    };
    float tcl = json_find_float(root, tcl_keys, 5);
    if (!isnan(tcl)) out->chlorine_total = tcl;

    /* Salzgehalt */
    const char *salt_keys[] = {"salt","salz","salinity","salt_level","NaCl","Salt"};
    float salt = json_find_float(root, salt_keys, 6);
    if (!isnan(salt)) out->salt = salt;

    /* Leitfähigkeit (µS/cm) */
    const char *cond_keys[] = {
        "Conductivity","conductivity","leitfaehigkeit","ec","EC","uS","tds","TDS"
    };
    float cond = json_find_float(root, cond_keys, 8);
    if (!isnan(cond) && cond > 0.0f) out->conductivity = cond;

    /* Pumpe aktiv */
    const char *pump_keys[] = {"pump","pump_active","pump_on","filter","filterpumpe","PUMP"};
    out->pump_active = json_find_bool(root, pump_keys, 6);

    /* Elektrolyse aktiv */
    const char *elec_keys[] = {
        "electrolysis","elektrolyse","elec","elec_active","electrolysis_on",
        "salt_generator","chlorinator","POWER","power"
    };
    out->electrolysis_active = json_find_bool(root, elec_keys, 9);

    /* Heizung */
    const char *heat_keys[] = {"heating","heater","heizung","heat_active"};
    out->heating_active = json_find_bool(root, heat_keys, 4);

    /* Laufzeiten (Sekunden oder Stunden – heuristisch) */
    const char *rt_keys[]  = {"runtime","pump_runtime","laufzeit","runtime_today"};
    float rt = json_find_float(root, rt_keys, 4);
    if (!isnan(rt)) {
        out->pump_runtime_today_s = (uint32_t)(rt < 100.0f ? rt * 3600.0f : rt);
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "Pool-Daten geparst: T=%.1f pH=%.2f Cl=%.2f pump=%d elec=%d",
             out->water_temp, out->ph, out->chlorine_free,
             out->pump_active, out->electrolysis_active);
}

/* ── Chunked-Transfer-Encoding Decoder ──────────────────────────── */
/**
 * Dekodiert HTTP/1.1 chunked encoding in-place.
 * Format: <hex-size>\r\n<data>\r\n ... 0\r\n\r\n
 * Gibt neue Body-Länge zurück.
 */
static int decode_chunked(char *buf, int len)
{
    char *src = buf;
    char *dst = buf;
    char *end = buf + len;

    while (src < end) {
        /* Chunk-Größe lesen (hex, bis \r oder \n) */
        char *lf = NULL;
        for (char *p = src; p < end; p++) {
            if (*p == '\n') { lf = p; break; }
        }
        if (!lf) break;

        long chunk_size = strtol(src, NULL, 16);
        src = lf + 1;  /* hinter \n springen (\r davor von strtol ignoriert) */

        if (chunk_size <= 0) break;  /* Terminal-Chunk (0) oder Fehler */
        if (src + chunk_size > end)  chunk_size = end - src;

        memmove(dst, src, (size_t)chunk_size);
        dst      += chunk_size;
        src      += chunk_size;

        /* Trailing \r\n nach Chunk-Daten überspringen */
        if (src < end && *src == '\r') src++;
        if (src < end && *src == '\n') src++;
    }
    *dst = '\0';
    return (int)(dst - buf);
}

/* ── Raw-Socket HTTP-Abruf ──────────────────────────────────────── */
/**
 * Sendet HTTP/1.1 GET-Request an den Pool-Controller.
 * HTTP/1.1 + Connection:close weil Tasmota WebServer kein HTTP/1.0 mag.
 */
static esp_err_t fetch_endpoint(const char *endpoint, pool_data_t *out)
{
    /* Adresse auflösen */
    struct hostent *he = gethostbyname(s_host);
    if (!he) {
        ESP_LOGW(TAG, "DNS-Fehler für %s", s_host);
        return ESP_FAIL;
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(s_port);
    memcpy(&addr.sin_addr, he->h_addr, he->h_length);

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return ESP_FAIL;

    /* Send- und Empfangs-Timeout */
    struct timeval tv = { .tv_sec = POOL_TIMEOUT_MS / 1000, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "Verbindung zu %s:%d fehlgeschlagen", s_host, s_port);
        close(sock);
        return ESP_FAIL;
    }

    /* HTTP/1.1 Request mit Connection:close — Tasmota WebServer braucht HTTP/1.1 */
    char req[256];
    int rlen = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Connection: close\r\n"
        "Accept: */*\r\n"
        "\r\n",
        endpoint, s_host);
    if (send(sock, req, rlen, 0) < 0) {
        close(sock);
        return ESP_FAIL;
    }

    /* Antwort lesen — lokaler SRAM-Zwischenpuffer für kompatibles recv() */
    int pos = 0;
    int n;
    char recv_tmp[512];
    while (pos < POOL_BUF_SIZE - 1) {
        int to_read = sizeof(recv_tmp);
        if (to_read > POOL_BUF_SIZE - 1 - pos) to_read = POOL_BUF_SIZE - 1 - pos;
        n = recv(sock, recv_tmp, to_read, 0);
        if (n <= 0) break;
        memcpy(s_buf + pos, recv_tmp, n);
        pos += n;
    }
    s_buf[pos] = '\0';
    if (n < 0) {
        ESP_LOGD(TAG, "recv() Ende: errno=%d (EAGAIN=%d = Timeout)", errno, EAGAIN);
    }
    close(sock);

    if (pos == 0) {
        ESP_LOGW(TAG, "Leere Antwort von %s%s (recv n=%d errno=%d)", s_host, endpoint, n, errno);
        return ESP_FAIL;
    }

    /* HTTP-Statuszeile prüfen: "HTTP/1.x 200 " */
    int status = 0;
    if (sscanf(s_buf, "HTTP/%*d.%*d %d", &status) != 1 || status != 200) {
        ESP_LOGW(TAG, "HTTP-Status %d von %s%s", status, s_host, endpoint);
        return ESP_FAIL;
    }

    /* Body nach doppeltem CRLF extrahieren */
    char *body = strstr(s_buf, "\r\n\r\n");
    if (!body) { body = s_buf; } else { body += 4; }
    while (*body == '\r' || *body == '\n') body++;

    int body_len = (int)(s_buf + pos - body);

    /* Chunked Transfer-Encoding dekodieren (HTTP/1.1 Tasmota) */
    if (strstr(s_buf, "Transfer-Encoding: chunked") ||
        strstr(s_buf, "transfer-encoding: chunked")) {
        body_len = decode_chunked(body, body_len);
        ESP_LOGD(TAG, "Chunked dekodiert → %d Bytes", body_len);
    }

    ESP_LOGI(TAG, "GET %s:%d%s → 200 (%d Bytes Body)",
             s_host, s_port, endpoint, body_len);

    /* Snippet für Diagnose */
    int snip = body_len < 127 ? body_len : 127;
    memcpy(out->raw_snippet, body, snip);
    out->raw_snippet[snip] = '\0';
    ESP_LOGI(TAG, "Body: %.127s", out->raw_snippet);

    if (body_len == 0) {
        ESP_LOGW(TAG, "Leerer Body nach Decode von %s%s", s_host, endpoint);
        return ESP_FAIL;
    }

    /* HTML oder JSON? */
    if (*body == '<') {
        parse_html(body, out);
    } else {
        parse_json(body, out);
    }

    return out->valid ? ESP_OK : ESP_FAIL;
}

/* ════════════════════════════════════════════════════════════════
   Öffentliche API
   ════════════════════════════════════════════════════════════════ */

esp_err_t pool_client_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    /* Initialdaten: alle Floats = NAN */
    s_data.water_temp       = NAN;
    s_data.air_temp         = NAN;
    s_data.ph               = NAN;
    s_data.orp              = NAN;
    s_data.chlorine_free    = NAN;
    s_data.chlorine_total   = NAN;
    s_data.salt             = NAN;
    s_data.flow             = NAN;
    s_data.valid            = false;

    ESP_LOGI(TAG, "Pool-Client initialisiert (Host: %s:%d)", s_host, s_port);
    return ESP_OK;
}

esp_err_t pool_client_poll(void)
{
    pool_data_t tmp = {0};
    tmp.water_temp    = NAN;
    tmp.air_temp      = NAN;
    tmp.ph            = NAN;
    tmp.orp           = NAN;
    tmp.chlorine_free = NAN;
    tmp.chlorine_total= NAN;
    tmp.salt          = NAN;
    tmp.flow          = NAN;

    esp_err_t ret = ESP_FAIL;

    if (s_ep_found) {
        /* Bekannten Endpunkt direkt verwenden */
        ret = fetch_endpoint(s_endpoint, &tmp);
        if (ret != ESP_OK) {
            /* Endpunkt nicht mehr erreichbar → neu suchen */
            ESP_LOGW(TAG, "Bekannter Endpunkt %s fehlgeschlagen, Suche neu…", s_endpoint);
            s_ep_found = false;
        }
    }

    if (!s_ep_found) {
        /* Alle Endpunkte durchprobieren */
        const char *endpoints[] = POOL_ENDPOINTS;
        for (int i = 0; i < POOL_ENDPOINT_COUNT; i++) {
            if (i > 0) vTaskDelay(pdMS_TO_TICKS(500)); /* ESP8266 braucht Pause */
            ret = fetch_endpoint(endpoints[i], &tmp);
            if (ret == ESP_OK && tmp.valid) {
                strncpy(s_endpoint, endpoints[i], sizeof(s_endpoint)-1);
                s_ep_found = true;
                ESP_LOGI(TAG, "Funktionierender Endpunkt gefunden: %s", s_endpoint);
                break;
            }
        }
    }

    if (ret == ESP_OK) {
        tmp.timestamp_us = esp_timer_get_time();
        strncpy(tmp.endpoint, s_endpoint, sizeof(tmp.endpoint)-1);

        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_data = tmp;
            xSemaphoreGive(s_mutex);
        }
    } else {
        ESP_LOGW(TAG, "Pool-Abruf fehlgeschlagen");
    }

    return ret;
}

void pool_client_get_data(pool_data_t *out)
{
    if (!out) return;
    if (!s_mutex) return;   /* pool_client_init() noch nicht aufgerufen */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_data;
        xSemaphoreGive(s_mutex);
    }
}

void pool_client_set_host(const char *host, uint16_t port)
{
    strncpy(s_host, host, sizeof(s_host)-1);
    s_port     = port;
    s_ep_found = false;   /* Endpunkt-Suche neu starten */
    ESP_LOGI(TAG, "Pool-Host geändert: %s:%d", s_host, s_port);
}
