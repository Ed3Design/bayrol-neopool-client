#pragma once
/**
 * @file pool_client.h
 * @brief HTTP-Client für die Pool-Steuerung / -Überwachung
 *
 * Gateway: Tasmota NeoPool gateway on your LAN (ESP32, RS485 → Bayrol Salt&Relax Pro)
 * Primärer Endpunkt: GET /cm?cmnd=Status%2010
 * Antwort: JSON mit StatusSNS.NeoPool (Temperature, pH.Value, Redox.Value, Hydrolysis, Pump)
 *
 * Fallback: generische JSON/HTML-Endpunkte für andere Pool-Controller (Bayrol, ESPHome, etc.)
 *
 * Typischer Ablauf:
 *   1. pool_client_init()       – einmalig beim Start
 *   2. pool_client_poll()       – wird vom CCU3-Polling-Task mitaufgerufen
 *   3. pool_client_get_data()   – liefert zuletzt gelesene Werte
 */

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Konfiguration ──────────────────────────────────────────────── */
#define POOL_HOST           "192.168.1.100"   /* Tasmota NeoPool Gateway — set to your gateway IP */
#define POOL_PORT           80
#define POOL_TIMEOUT_MS     4000
#define POOL_BUF_SIZE       8192   /* Tasmota Status-10-Antwort kann >4KB sein */

/**
 * Reihenfolge der Endpunkte die probiert werden.
 * Der erste der antwortet und valide Daten liefert wird dauerhaft verwendet.
 *
 * Tasmota NeoPool: /cm?cmnd=Status%2010  → StatusSNS.NeoPool JSON
 * Fallback:        generische REST-Endpunkte für andere Pool-Controller
 */
#define POOL_ENDPOINTS      { "/cm?cmnd=Status%2010", "/", "/api", "/status", "/data", "/pool" }
#define POOL_ENDPOINT_COUNT 6

/* ── Datenstruktur ──────────────────────────────────────────────── */
typedef struct {
    /* Messwerte (NAN wenn nicht verfügbar) */
    float   water_temp;         /**< Wassertemperatur °C       */
    float   air_temp;           /**< Lufttemperatur °C         */
    float   ph;                 /**< pH-Wert (0..14)           */
    float   orp;                /**< Redox-Potential mV        */
    float   chlorine_free;      /**< Freies Chlor mg/l         */
    float   chlorine_total;     /**< Gesamtchlor mg/l          */
    float   salt;               /**< Salzgehalt g/l            */
    float   flow;               /**< Durchfluss l/h            */
    float   conductivity;       /**< Leitfähigkeit µS/cm       */

    /* Schaltzustände */
    bool    pump_active;        /**< Filterpumpe läuft         */
    bool    electrolysis_active;/**< Elektrolyse aktiv         */
    bool    heating_active;     /**< Heizung aktiv             */
    bool    uv_active;          /**< UV-Anlage aktiv           */

    /* Laufzeiten */
    uint32_t pump_runtime_today_s;  /**< Pumpen-Laufzeit heute (s) */
    uint32_t elec_runtime_today_s;  /**< Elektrolyse-Laufzeit heute (s) */

    /* Metadaten */
    bool     valid;             /**< true wenn min. 1 Wert gelesen */
    int64_t  timestamp_us;      /**< esp_timer_get_time() bei letztem Poll */
    char     endpoint[64];      /**< Endpunkt der zuletzt erfolgreich war */
    char     raw_snippet[128];  /**< Erste 128 Zeichen der letzten Antwort */
} pool_data_t;

/* ── Öffentliche API ────────────────────────────────────────────── */

/**
 * @brief Pool-Client initialisieren.
 *        Startet keinen eigenen Task – Poll wird manuell aufgerufen.
 */
esp_err_t pool_client_init(void);

/**
 * @brief Daten vom Pool-Controller abrufen (blockierend, max. POOL_TIMEOUT_MS).
 *        Sicher aus dem CCU3-Polling-Task (Core 1) aufrufbar.
 *
 * @return ESP_OK bei Erfolg, ESP_ERR_TIMEOUT / ESP_FAIL bei Fehler
 */
esp_err_t pool_client_poll(void);

/**
 * @brief Zuletzt gelesene Pool-Daten zurückgeben (thread-safe Kopie).
 * @param out  Zeiger auf pool_data_t, wird mit aktuellen Werten befüllt.
 */
void pool_client_get_data(pool_data_t *out);

/**
 * @brief IP-Adresse / Port zur Laufzeit ändern (z.B. aus NVS geladen).
 */
void pool_client_set_host(const char *host, uint16_t port);

#ifdef __cplusplus
}
#endif
