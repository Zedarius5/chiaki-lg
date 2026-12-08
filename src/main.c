#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <stdbool.h>
#include <inttypes.h>
#include <unistd.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <fcntl.h>
#include <errno.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <json-c/json.h>

#include <chiaki/session.h>
#include <chiaki/discovery.h>
#include <chiaki/log.h>
#include <chiaki/base64.h>
#include <curl/curl.h>
// For PSN Remote Play session nonces (data1/data2)
#include <openssl/rand.h>
#include <openssl/evp.h>
// chiaki/remote/holepunch.h no longer needed — PSN wakeup is done
// with direct curl calls to avoid the library's broken SSL paths.

#include <ss4s.h>

#include "config.h"
#include "video.h"
#include "audio.h"
#include "input.h"
#include "ui.h"
#include "stats.h"
#include "config_import.h"
#include "discover.h"

#define APP_DIR     "/media/developer/apps/usr/palm/applications/org.homebrew.chiaki"
#define CONFIG_PATH APP_DIR "/config.json"
#define LOG_PATH    "/tmp/chiaki.log"

// ── Global state ──────────────────────────────────────────────────────────────

// g_should_exit: set by SDL_QUIT (Home button) or SIGTERM — fully exit, no reconnect
// g_session_ended: set by CHIAKI_EVENT_QUIT — session finished, check reason for reconnect
static volatile bool g_should_exit   = false;
static volatile bool g_session_ended = false;
static volatile ChiakiQuitReason g_quit_reason = CHIAKI_QUIT_REASON_NONE;
static volatile bool g_ps5_sleeping  = false;  // PS5 initiated Rest Mode
static volatile bool g_back_to_menu  = false;  // leave the stream, show the main menu
static volatile bool g_session_connected = false;  // PS5 accepted the login

static ChiakiSession  g_session;
static SDL_Window    *g_window   = NULL;
static SDL_Renderer  *g_renderer = NULL;
static InputContext  *g_input_ctx = NULL;   // for "press any button" screens

// Set to true once we receive the first video sample.
// (Written from Chiaki's video callback thread; read from the SDL loop.)
volatile bool g_have_video_frame = false;

// Global log file — accessible via app_log() from audio.c / video.c
FILE *g_log_file   = NULL;
int   g_log_level  = 0x1c;  // default: INFO|WARNING|ERROR until config loads

// ── Shared log helpers ────────────────────────────────────────────────────────

// app_log_always: unconditional — bypasses log_level gate entirely.
// Use for wakeup/probe status, session lifecycle, and anything that must
// appear regardless of what level the user configured.
void app_log_always(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (g_log_file) {
        va_start(ap, fmt);
        vfprintf(g_log_file, fmt, ap);
        va_end(ap);
        fflush(g_log_file);
    }
}

// app_log: INFO-gated — for high-volume operational chatter.
void app_log(const char *fmt, ...)
{
    if (!(g_log_level & 0x04)) return;  // INFO bit not set — suppress
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (g_log_file) {
        va_start(ap, fmt);
        vfprintf(g_log_file, fmt, ap);
        va_end(ap);
        fflush(g_log_file);
    }
}

// ── Logging ───────────────────────────────────────────────────────────────────

// ChiakiLogLevel is a BITMASK: DEBUG=1, VERBOSE=2, INFO=4, WARNING=8, ERROR=16.
static const char *chiaki_level_str(ChiakiLogLevel level)
{
    switch (level) {
    case CHIAKI_LOG_DEBUG:   return "DEBUG";
    case CHIAKI_LOG_VERBOSE: return "VERBOSE";
    case CHIAKI_LOG_INFO:    return "INFO";
    case CHIAKI_LOG_WARNING: return "WARNING";
    case CHIAKI_LOG_ERROR:   return "ERROR";
    default:                 return "LOG";
    }
}

static void log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
    const char *lvl = chiaki_level_str(level);
    fprintf(stderr, "[CHIAKI][%s] %s\n", lvl, msg);
    if (g_log_file) {
        fprintf(g_log_file, "[CHIAKI][%s] %s\n", lvl, msg);
        fflush(g_log_file);
    }
}

// ── Session callbacks ─────────────────────────────────────────────────────────

static void session_event_cb(ChiakiEvent *event, void *user)
{
    switch (event->type)
    {
    case CHIAKI_EVENT_CONNECTED:
        app_log_always("[APP] Connected to PS5\n");
        g_session_connected = true;
        break;
    case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
        app_log("[APP] PIN requested — register first using chiaki-ng on PC\n");
        chiaki_session_set_login_pin(&g_session,
            (const uint8_t *)"0000", 4);
        break;
    // DualSense effects: passed to the controller by input.c.
    case CHIAKI_EVENT_RUMBLE:
        input_ds_rumble(g_input_ctx, event->rumble.left, event->rumble.right);
        break;
    case CHIAKI_EVENT_TRIGGER_EFFECTS:
        input_ds_trigger_effects(g_input_ctx,
                                 event->trigger_effects.type_left,  event->trigger_effects.left,
                                 event->trigger_effects.type_right, event->trigger_effects.right);
        break;
    case CHIAKI_EVENT_HAPTIC_INTENSITY:
        input_ds_haptic_intensity(g_input_ctx, event->intensity);
        break;
    case CHIAKI_EVENT_TRIGGER_INTENSITY:
        input_ds_trigger_intensity(g_input_ctx, event->intensity);
        break;
    case CHIAKI_EVENT_LED_COLOR:
        input_ds_led(g_input_ctx, event->led_state);
        break;
    case CHIAKI_EVENT_QUIT:
        // Log the reason so we can diagnose what triggered the disconnect.
        app_log_always("[APP] Session quit: reason=%d (%s) reason_str=%s\n",
                event->quit.reason,
                chiaki_quit_reason_string(event->quit.reason),
                event->quit.reason_str ? event->quit.reason_str : "(none)");
        g_quit_reason  = event->quit.reason;
        g_session_ended = true;
        // Detect PS5 Rest Mode via reason_str (no dedicated enum in this chiaki-ng version).
        // When the PS5 enters Rest Mode mid-stream it sends "Server shutting down".
        // Set flags so the event loop exits and we do not reconnect.
        if (event->quit.reason_str &&
            (strstr(event->quit.reason_str, "sleep") ||
             strstr(event->quit.reason_str, "standby") ||
             strstr(event->quit.reason_str, "shutting down")))
        {
            app_log("[APP] PS5 entered Rest Mode (%s) -- exiting\n",
                    event->quit.reason_str);
            g_ps5_sleeping = true;
            g_should_exit  = true;
        }
        break;
    default:
        break;
    }
}

static void haptics_frame_cb(uint8_t *buf, size_t buf_size, void *user)
{
    input_ds_haptics_frame((InputContext *)user, buf, buf_size);
}

// ── Signal handler ────────────────────────────────────────────────────────────
// SIGTERM is sent by webOS when the user force-closes the app.
// Treat it as a deliberate exit — no reconnect.
static void sig_handler(int sig)
{
    app_log_always("[APP] Signal %d received — exiting\n", sig);
    g_should_exit   = true;
    g_session_ended = true;
}

// ── Wakeup ────────────────────────────────────────────────────────────────────

static void do_wakeup(AppConfig *cfg, ChiakiLog *log)
{
    uint8_t account_id[8];
    size_t decoded_len = sizeof(account_id);
    if (chiaki_base64_decode(cfg->psn_account_id_b64,
                             strlen(cfg->psn_account_id_b64),
                             account_id, &decoded_len) != CHIAKI_ERR_SUCCESS)
    {
        app_log_always("[WAKEUP] Failed to decode psn_account_id — check config\n");
        return;
    }
    uint64_t credential = *(uint64_t *)account_id;

    // Send unicast to the PS5's IP address.
    app_log("[WAKEUP] Sending packet (unicast) to %s\n", cfg->host);
    ChiakiErrorCode err = chiaki_discovery_wakeup(log, NULL, cfg->host,
                                                  credential, cfg->ps5);
    if (err != CHIAKI_ERR_SUCCESS)
        app_log_always("[WAKEUP] Unicast failed: %s\n", chiaki_error_string(err));

    // Also send to the subnet broadcast address (x.x.x.255).
    // Some PS5 firmware/router combinations drop unicast UDP 987 in rest mode.
    char broadcast[32];
    strncpy(broadcast, cfg->host, sizeof(broadcast) - 1);
    broadcast[sizeof(broadcast) - 1] = '\0';
    char *last_dot = strrchr(broadcast, '.');
    if (last_dot)
    {
        strcpy(last_dot + 1, "255");
        app_log("[WAKEUP] Sending packet (broadcast) to %s\n", broadcast);
        err = chiaki_discovery_wakeup(log, NULL, broadcast, credential, cfg->ps5);
        if (err != CHIAKI_ERR_SUCCESS)
            app_log_always("[WAKEUP] Broadcast failed: %s\n", chiaki_error_string(err));
    }
}


// ── SSL / CA certificate setup ───────────────────────────────────────────────
// CA bundle found at startup.  libcurl does NOT read CURL_CA_BUNDLE from the
// environment (only the curl command-line tool does), so each PSN request
// passes this path explicitly via CURLOPT_CAINFO.
static const char *g_ca_bundle = NULL;

static void setup_ssl_ca_bundle(void)
{
    static const char *ca_paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
        "/usr/share/ca-certificates/ca-certificates.crt",
        "/media/developer/apps/usr/palm/applications/org.homebrew.chiaki/cacert.pem",
        NULL
    };
    const char *existing = getenv("CURL_CA_BUNDLE");
    if (existing && existing[0] && access(existing, R_OK) == 0) {
        g_ca_bundle = existing;
        app_log_always("[SSL] Using CURL_CA_BUNDLE=%s (preset)\n", existing);
        return;
    }
    for (int i = 0; ca_paths[i]; i++) {
        if (access(ca_paths[i], R_OK) == 0) {
            setenv("CURL_CA_BUNDLE", ca_paths[i], 1);
            setenv("SSL_CERT_FILE",  ca_paths[i], 1);
            g_ca_bundle = ca_paths[i];
            app_log_always("[SSL] Found CA bundle: %s\n", ca_paths[i]);
            return;
        }
    }
    app_log_always("[SSL] WARNING: No CA bundle found - PSN cloud wakeup will be "
                   "refused (certificates can't be checked); local wakeup still works\n");
}

// ── PSN cloud wakeup (direct HTTP — no chiaki holepunch library) ─────────────
// The chiaki-ng holepunch library creates its own internal curl handles with
// SSL verification pointed at build-time CA paths that don't exist on webOS.
// We can't fix the library's handles, so we implement the PSN wakeup API
// calls ourselves using curl handles we control.
//
// PSN OAuth credentials — public, baked into all chiaki-ng releases.
#define PSN_CLIENT_ID     "ba495a24-818c-472b-b12d-ff231c1b5745"
#define PSN_CLIENT_SECRET "mvaiZkRsAsI1IBkY"
#define PSN_TOKEN_URL     "https://ca.account.sony.com/api/authz/v3/oauth/token"
#define PSN_SCOPE \
    "psn:clientapp " \
    "referenceDataService:countryConfig.read " \
    "pushNotification:webSocket.desktop.connect " \
    "sessionManager:remotePlaySession.system.update"

// PSN API endpoints
#define PSN_DEVICES_URL \
    "https://web.np.playstation.com/api/cloudAssistedNavigation/v2/users/me/clients" \
    "?platform=PS5&includeFields=device&limit=10&offset=0"
#define PSN_SESSION_URL \
    "https://web.np.playstation.com/api/sessionManager/v1/remotePlaySessions"
#define PSN_COMMAND_URL \
    "https://web.np.playstation.com/api/cloudAssistedNavigation/v2/users/me/commands"


typedef struct { char *buf; size_t len; } CurlBuf;

// Generate a 16-byte random nonce and base64-encode it into out (NUL-terminated).
// Output length will be 24 chars + NUL.
static bool psn_make_b64_nonce(char out[32])
{
    unsigned char raw[16];
    if (RAND_bytes(raw, (int)sizeof(raw)) != 1)
        return false;
    int n = EVP_EncodeBlock((unsigned char *)out, raw, (int)sizeof(raw));
    if (n <= 0 || n >= 31)
        return false;
    out[n] = '\0';
    return true;
}

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    CurlBuf *b = (CurlBuf *)userdata;
    size_t total = size * nmemb;
    char *tmp = realloc(b->buf, b->len + total + 1);
    if (!tmp) return 0;
    b->buf = tmp;
    memcpy(b->buf + b->len, ptr, total);
    b->len += total;
    b->buf[b->len] = '\0';
    return total;
}

// Helper: set common curl options for PSN HTTPS calls
static void psn_curl_common(CURL *curl, CurlBuf *resp)
{
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,     resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,       15L);
    // Always verify Sony's certificate.  These requests carry the PSN refresh
    // token; with verification off, anyone on the network could pose as Sony
    // and capture it.  If no CA bundle was found the request simply fails
    // and we fall back to local (UDP) wakeup.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    if (g_ca_bundle)
        curl_easy_setopt(curl, CURLOPT_CAINFO, g_ca_bundle);
}

// ── Token refresh ────────────────────────────────────────────────────────────
static char *psn_refresh_access_token(const char *refresh_token)
{
    CURL *curl = curl_easy_init();
    if (!curl) { app_log_always("[PSN] curl_easy_init failed\n"); return NULL; }

    const char *token = refresh_token;
    if (strncmp(token, "v3.", 3) == 0) {
        token += 3;
        app_log_always("[PSN] Stripped 'v3.' prefix from refresh token\n");
    }
    app_log_always("[PSN] Refresh token: %.8s... (len=%zu)\n", token, strlen(token));

    char *enc_token = curl_easy_escape(curl, token, 0);
    char *enc_scope = curl_easy_escape(curl, PSN_SCOPE, 0);
    char body[4096];
    snprintf(body, sizeof(body),
        "grant_type=refresh_token&refresh_token=%s&scope=%s", enc_token, enc_scope);
    curl_free(enc_token);
    curl_free(enc_scope);

    CurlBuf resp = {0};
    struct curl_slist *hdrs = curl_slist_append(NULL,
        "Content-Type: application/x-www-form-urlencoded");
    curl_easy_setopt(curl, CURLOPT_URL,       PSN_TOKEN_URL);
    curl_easy_setopt(curl, CURLOPT_POST,      1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_USERNAME,  PSN_CLIENT_ID);
    curl_easy_setopt(curl, CURLOPT_PASSWORD,  PSN_CLIENT_SECRET);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    psn_curl_common(curl, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        app_log_always("[PSN] Token refresh curl error: %s\n", curl_easy_strerror(rc));
        free(resp.buf);
        return NULL;
    }
    app_log_always("[PSN] Token endpoint HTTP %ld (%zu bytes)\n", http_code, resp.len);
    if (http_code != 200) {
        app_log_always("[PSN] Token refresh failed: %.512s\n", resp.buf ? resp.buf : "");
        free(resp.buf);
        return NULL;
    }

    char *access_token = NULL;
    if (resp.buf) {
        struct json_object *root = json_tokener_parse(resp.buf);
        if (root) {
            struct json_object *tok;
            if (json_object_object_get_ex(root, "access_token", &tok))
                access_token = strdup(json_object_get_string(tok));
            json_object_put(root);
        }
        free(resp.buf);
    }
    if (access_token)
        app_log_always("[PSN] Token refresh OK (len=%zu)\n", strlen(access_token));
    else
        app_log_always("[PSN] Could not parse access_token\n");
    return access_token;
}

// ── List PSN devices ─────────────────────────────────────────────────────────
// Returns the duid of the first PS5 with Remote Play enabled, or NULL.
static char *psn_list_devices(const char *access_token)
{
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    char auth_hdr[512];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_token);
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, auth_hdr);

    CurlBuf resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, PSN_DEVICES_URL);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    psn_curl_common(curl, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        app_log_always("[PSN] list_devices curl error: %s\n", curl_easy_strerror(rc));
        free(resp.buf);
        return NULL;
    }
    app_log_always("[PSN] list_devices HTTP %ld (%zu bytes)\n", http_code, resp.len);

    if (http_code != 200 || !resp.buf) {
        free(resp.buf);
        return NULL;
    }

    // Parse device list — structure from API:
    // {"clients":[{"device":{"name":"PS5-616","enabledFeatures":["remotePlay"],...},"duid":"...","platform":"PS5"}]}
    char *duid = NULL;
    struct json_object *root = json_tokener_parse(resp.buf);
    if (root) {
        struct json_object *clients;
        if (json_object_object_get_ex(root, "clients", &clients)) {
            int n = json_object_array_length(clients);
            app_log_always("[PSN] Found %d device(s)\n", n);
            for (int i = 0; i < n; i++) {
                struct json_object *client = json_object_array_get_idx(clients, i);
                struct json_object *device_obj, *duid_obj;

                // Name is nested: client.device.name
                const char *dname = "?";
                bool rp_enabled = false;
                if (json_object_object_get_ex(client, "device", &device_obj)) {
                    struct json_object *name_obj;
                    if (json_object_object_get_ex(device_obj, "name", &name_obj))
                        dname = json_object_get_string(name_obj);

                    // Check enabledFeatures array for "remotePlay"
                    struct json_object *features;
                    if (json_object_object_get_ex(device_obj, "enabledFeatures", &features)) {
                        int nf = json_object_array_length(features);
                        for (int j = 0; j < nf; j++) {
                            const char *feat = json_object_get_string(
                                json_object_array_get_idx(features, j));
                            if (feat && strcmp(feat, "remotePlay") == 0) {
                                rp_enabled = true;
                                break;
                            }
                        }
                    }
                }

                app_log_always("[PSN]   [%d] name=%s  remotePlay=%d\n", i, dname, rp_enabled);

                if (rp_enabled && !duid) {
                    if (json_object_object_get_ex(client, "duid", &duid_obj))
                        duid = strdup(json_object_get_string(duid_obj));
                }
            }
        } else {
            app_log_always("[PSN] No 'clients' key — top-level keys:");
            json_object_object_foreach(root, key, val) {
                (void)val;
                app_log_always(" %s", key);
            }
            app_log_always("\n");
        }
        json_object_put(root);
    }
    free(resp.buf);

    if (duid)
        app_log_always("[PSN] Selected device duid=%s\n", duid);
    else
        app_log_always("[PSN] No suitable device found\n");
    return duid;
}

// ── Send wakeup via PSN session manager ──────────────────────────────────────
// ── Decode base64 PSN account ID to numeric string ───────────────────────────
// PSN stores account IDs as 8-byte big-endian values, base64-encoded.
// The API wants the decimal string representation.
static bool psn_decode_account_id(const char *b64, char *out, size_t out_sz)
{
    // base64 decode (simple inline — input is always 12 chars for 8 bytes)
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t buf[8];
    size_t b64_len = strlen(b64);
    size_t pad = 0;
    if (b64_len > 0 && b64[b64_len-1] == '=') pad++;
    if (b64_len > 1 && b64[b64_len-2] == '=') pad++;

    size_t out_len = 0;
    uint32_t accum = 0;
    int bits = 0;
    for (size_t i = 0; i < b64_len && b64[i] != '='; i++) {
        const char *p = strchr(t, b64[i]);
        if (!p) continue;
        accum = (accum << 6) | (uint32_t)(p - t);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_len < sizeof(buf))
                buf[out_len++] = (uint8_t)(accum >> bits);
            accum &= (1u << bits) - 1;
        }
    }
    if (out_len != 8) {
        app_log_always("[PSN] account_id base64 decode: expected 8 bytes, got %zu\n", out_len);
        return false;
    }

    // Little-endian uint64 (PSN stores account ID as LE bytes in base64)
    uint64_t id = 0;
    for (int i = 7; i >= 0; i--)
        id = (id << 8) | buf[i];

    snprintf(out, out_sz, "%" PRIu64, id);
    return true;
}

// ── Generate a client device UID ─────────────────────────────────────────────
// chiaki-ng client DUIDs are 48 hex chars starting with "0000000700410080".
// We generate a deterministic one from a seed so it's stable across runs.
static void psn_make_client_duid(char *out, size_t out_sz)
{
    // Simple hash of our app identity for the random portion
    const char *seed = "org.homebrew.chiaki-webos-client-001";
    uint8_t hash[16] = {0};
    for (size_t i = 0; seed[i]; i++)
        hash[i % 16] ^= (uint8_t)seed[i];
    // Standard prefix (0000000700410080) + 32 hex chars from hash
    snprintf(out, out_sz,
        "0000000700410080"
        "%02x%02x%02x%02x%02x%02x%02x%02x"
        "%02x%02x%02x%02x%02x%02x%02x%02x",
        hash[0], hash[1], hash[2], hash[3], hash[4], hash[5],
        hash[6], hash[7], hash[8], hash[9], hash[10], hash[11],
        hash[12], hash[13], hash[14], hash[15]);
}

// ── Step 1: Create a Remote Play session on PSN ──────────────────────────────
// Returns the sessionId on success, or NULL on failure.
// Creating the session triggers a PSN notification to the PS5.
static char *psn_create_session(const char *access_token, const char *account_id,
                                const char *client_duid, char **out_member_device_uid)
{
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    if (out_member_device_uid)
        *out_member_device_uid = NULL;

    char auth_hdr[512];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_token);
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, auth_hdr);
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");

    // Match the exact body format from chiaki-ng logs:
    // {"remotePlaySessions":[{"members":[{"accountId":"me","deviceUniqueId":"me","platform":"me","pushContexts":[{"pushContextId":"<uuid>"}]}]}]}
    // Note: accountId/deviceUniqueId/platform are all "me" — server resolves from bearer token.
    // pushContexts is REQUIRED — we generate a random UUID since we don't have a WebSocket.
    // The session creation itself triggers PSN to send an SQS wakeup to the PS5.
    char push_uuid[64];
    snprintf(push_uuid, sizeof(push_uuid),
        "%08x-%04x-%04x-%04x-%08x%04x",
        (unsigned)time(NULL), (unsigned)(rand() & 0xFFFF),
        0x4000 | (rand() & 0x0FFF),
        0x8000 | (rand() & 0x3FFF),
        (unsigned)rand(), (unsigned)(rand() & 0xFFFF));

    char body[2048];
    snprintf(body, sizeof(body),
        "{\"remotePlaySessions\":[{\"members\":[{"
            "\"accountId\":\"me\","
            "\"deviceUniqueId\":\"me\","
            "\"platform\":\"me\","
            "\"pushContexts\":[{\"pushContextId\":\"%s\"}]"
        "}]}]}",
        push_uuid);


    CurlBuf resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, PSN_SESSION_URL);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    psn_curl_common(curl, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        app_log_always("[PSN] Session create curl error: %s\n", curl_easy_strerror(rc));
        free(resp.buf);
        return NULL;
    }
    app_log_always("[PSN] Session create HTTP %ld (%zu bytes)\n", http_code, resp.len);

    if (http_code < 200 || http_code >= 300 || !resp.buf) {
        free(resp.buf);
        return NULL;
    }

    // Parse sessionId from response:
    // {"remotePlaySessions":[{"sessionId":"...", ...}]}
    char *session_id = NULL;
    struct json_object *root = json_tokener_parse(resp.buf);
    if (root) {
        struct json_object *sessions;
        if (json_object_object_get_ex(root, "remotePlaySessions", &sessions) &&
            json_object_array_length(sessions) > 0)
        {
            struct json_object *first = json_object_array_get_idx(sessions, 0);
            struct json_object *sid;
            if (json_object_object_get_ex(first, "sessionId", &sid))
                session_id = strdup(json_object_get_string(sid));
            if (out_member_device_uid) {
                struct json_object *members;
                if (json_object_object_get_ex(first, "members", &members) &&
                    json_object_array_length(members) > 0)
                {
                    struct json_object *m0 = json_object_array_get_idx(members, 0);
                    struct json_object *mdu;
                    if (json_object_object_get_ex(m0, "deviceUniqueId", &mdu))
                        *out_member_device_uid = strdup(json_object_get_string(mdu));
                }
            }
        }
        json_object_put(root);
    }
    free(resp.buf);

    if (session_id)
        app_log_always("[PSN] Session created: %s\n", session_id);
        if (out_member_device_uid && *out_member_device_uid)
            app_log_always("[PSN] Session member deviceUniqueId: %s\n", *out_member_device_uid);
    else
        app_log_always("[PSN] Could not parse sessionId from response\n");
    return session_id;
}

// ── Step 2: Start session — sends SQS wakeup to the PS5 ─────────────────────
static bool psn_start_session(const char *access_token,
                              const char *duid,
                              const char *account_id,
                              const char *session_id)
{
    CURL *curl = curl_easy_init();
    if (!curl)
        return false;

    // IMPORTANT:
    // The "start session / wake" request is sent to the CAN (cloudAssistedNavigation) commands
    // endpoint, NOT to the sessionManager sessionMessage endpoint.
    //
    // chiaki-ng uses:
    //   https://web.np.playstation.com/api/cloudAssistedNavigation/v2/users/me/commands
    //
    // Posting to /remotePlaySessions/<id>/sessionMessage expects a message envelope (to/payload)
    // and will return 4xx/202 but won't reliably wake the console.

    const char *url = PSN_COMMAND_URL;
    app_log_always("[PSN] Session command URL: %s\n", url);

    char auth_hdr[512];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_token);

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, auth_hdr);
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");

    // Build initialParams exactly like chiaki-ng (JSON-as-string with escaped quotes)
    char data1_b64[32], data2_b64[32];
    if (!psn_make_b64_nonce(data1_b64) || !psn_make_b64_nonce(data2_b64))
    {
        app_log_always("[PSN] Failed to generate random nonces for initialParams\n");
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);
        return false;
    }

    char initial_params[1024];
    snprintf(initial_params, sizeof(initial_params),
            "{\\\"accountId\\\":%s,"
            "\\\"roomId\\\":0,"
            "\\\"sessionId\\\":\\\"%s\\\","
            "\\\"clientType\\\":\\\"Windows\\\","
            "\\\"data1\\\":\\\"%s\\\","
            "\\\"data2\\\":\\\"%s\\\"}",
            account_id, session_id, data1_b64, data2_b64);

    // Command envelope (this is what yields HTTP 200 + {"commandId":...} in chiaki-ng logs)
    char body[2048];
    snprintf(body, sizeof(body),
            "{"
              "\"commandDetail\":{"
                "\"commandType\":\"remotePlay\","
                "\"duid\":\"%s\","
                "\"messageDestination\":\"SQS\","
                "\"parameters\":{"
                  "\"initialParams\":\"%s\""
                "},"
                "\"platform\":\"PS5\""
              "}"
            "}",
            duid, initial_params);


    CurlBuf resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    psn_curl_common(curl, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (rc != CURLE_OK)
        app_log_always("[PSN] Session command curl error: %s\n", curl_easy_strerror(rc));

    if (resp.buf && resp.len)
        app_log_always("[PSN] Session command HTTP %ld (%zu bytes): %s\n",
                       http_code, resp.len, resp.buf);
    else
        app_log_always("[PSN] Session command HTTP %ld (0 bytes)\n", http_code);

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(resp.buf);

    return (rc == CURLE_OK) && (http_code >= 200 && http_code < 300);
}


// ── Cleanup: delete session ──────────────────────────────────────────────────
static void psn_delete_session(const char *access_token, const char *session_id)
{
    CURL *curl = curl_easy_init();
    if (!curl) return;

    char url[1024];
    snprintf(url, sizeof(url), "%s/%s/members/me", PSN_SESSION_URL, session_id);

    char auth_hdr[512];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_token);
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, auth_hdr);

    CurlBuf resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    psn_curl_common(curl, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    app_log_always("[PSN] Session delete HTTP %ld\n", http_code);
    free(resp.buf);
}

// ── PSN wakeup orchestrator ──────────────────────────────────────────────────
static void do_psn_wakeup(AppConfig *cfg, ChiakiLog *log)
{
    app_log_always("[PSN] Starting PSN cloud wakeup sequence\n");

    // Step 0: Decode PSN account ID from base64 to numeric string
    char account_id[32];
    if (!cfg->psn_account_id_b64 || !cfg->psn_account_id_b64[0] ||
        !psn_decode_account_id(cfg->psn_account_id_b64, account_id, sizeof(account_id)))
    {
        app_log_always("[PSN] No valid psn_account_id — falling back to UDP wakeup\n");
        do_wakeup(cfg, log);
        return;
    }
    app_log_always("[PSN] Account ID: %s\n", account_id);

    // Step 1: Refresh access token
    char *access_token = psn_refresh_access_token(cfg->psn_refresh_token);
    if (!access_token) {
        app_log_always("[PSN] No access_token — falling back to UDP wakeup\n");
        do_wakeup(cfg, log);
        return;
    }

    // Step 2: List devices to find PS5's duid
    char *duid = psn_list_devices(access_token);
    if (!duid) {
        app_log_always("[PSN] Could not find PS5 device — falling back to UDP wakeup\n");
        free(access_token);
        do_wakeup(cfg, log);
        return;
    }

    // Step 3: Generate our client device UID
    char client_duid[128];
    psn_make_client_duid(client_duid, sizeof(client_duid));
    app_log_always("[PSN] Client duid: %s\n", client_duid);

    // Step 4: Create Remote Play session on PSN
    char *session_id = psn_create_session(access_token, account_id, client_duid, NULL);
    if (!session_id) {
        app_log_always("[PSN] Session creation failed — falling back to UDP wakeup\n");
        free(duid);
        free(access_token);
        do_wakeup(cfg, log);
        return;
    }

    // Step 5: Start session — sends SQS wakeup push to PS5
    bool ok = psn_start_session(access_token, duid, account_id, session_id);

    // Step 6: Clean up the session (best-effort)
    psn_delete_session(access_token, session_id);
    free(session_id);
    free(duid);
    free(access_token);

    if (ok) {
        app_log_always("[PSN] Cloud wakeup sent successfully — waiting for PS5\n");
    } else {
        app_log_always("[PSN] Cloud wakeup command failed — falling back to UDP wakeup\n");
        do_wakeup(cfg, log);
    }
}

// ── webOS version detection ───────────────────────────────────────────────────
// Reads /var/run/nyx/os_info.json (always present on webOS) and returns the
// correct SS4S module name for the detected webOS major version:
//   webOS 5+  →  "ndl-webos5"  (NDL_DirectMedia_DL_Initialize / dlopen-based API)
//   webOS 4.x →  "ndl-webos4"  (NDL_DirectMediaInit / direct-link API)
//
// Falls back through two secondary checks if the primary file is unreadable,
// then defaults to "ndl-webos5" (the most common case for recent LG TVs).
static const char *detect_webos_ss4s_module(void)
{
    // ── Primary: /var/run/nyx/os_info.json ───────────────────────────────────
    // Present on every webOS device. Contains "core_os_release":"X.Y.Z".
    static const char *nyx_paths[] = {
        "/var/run/nyx/os_info.json",
        "/etc/nyx/os_info.json",
        NULL
    };
    for (int pi = 0; nyx_paths[pi]; pi++) {
        FILE *f = fopen(nyx_paths[pi], "r");
        if (!f) continue;
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';

        // Look for "core_os_release":"X..." or "webos_release":"X..."
        static const char *keys[] = {
            "core_os_release", "webos_release", "release", NULL
        };
        for (int ki = 0; keys[ki]; ki++) {
            char *p = strstr(buf, keys[ki]);
            if (!p) continue;
            p = strchr(p, ':');
            if (!p) continue;
            // Skip : whitespace "
            while (*p && (*p == ':' || *p == ' ' || *p == '"')) p++;
            int major = atoi(p);
            if (major >= 5) {
                app_log_always("[AUTO] webOS %d detected via %s — using ndl-webos5\n",
                               major, nyx_paths[pi]);
                return "ndl-webos5";
            }
            if (major == 4) {
                app_log_always("[AUTO] webOS %d detected via %s — using ndl-webos4\n",
                               major, nyx_paths[pi]);
                return "ndl-webos4";
            }
            if (major > 0) {
                // webOS 3 or unknown old version — ndl-webos4 is the safer bet
                // (esplayer backend is not supported in this build)
                app_log_always("[AUTO] webOS %d detected via %s — defaulting ndl-webos4\n",
                               major, nyx_paths[pi]);
                return "ndl-webos4";
            }
        }
        app_log_always("[AUTO] Could not parse version from %s\n", nyx_paths[pi]);
    }

    // ── Secondary: probe NDL shared library version ──────────────────────────
    // webOS 5+ ships libndl-directmedia2.so; webOS 4 has libndl-directmedia.so only.
    static const char *ndl2_paths[] = {
        "/usr/lib/libndl-directmedia2.so",
        "/usr/lib/libndl-directmedia2.so.1",
        "/usr/local/lib/libndl-directmedia2.so",
        NULL
    };
    for (int i = 0; ndl2_paths[i]; i++) {
        if (access(ndl2_paths[i], F_OK) == 0) {
            app_log_always("[AUTO] Found %s — using ndl-webos5\n", ndl2_paths[i]);
            return "ndl-webos5";
        }
    }
    static const char *ndl1_paths[] = {
        "/usr/lib/libndl-directmedia.so",
        "/usr/lib/libndl-directmedia.so.1",
        NULL
    };
    for (int i = 0; ndl1_paths[i]; i++) {
        if (access(ndl1_paths[i], F_OK) == 0) {
            app_log_always("[AUTO] Found %s (no v2) — using ndl-webos4\n", ndl1_paths[i]);
            return "ndl-webos4";
        }
    }

    // ── Final fallback ───────────────────────────────────────────────────────
    app_log_always("[AUTO] webOS version unknown — defaulting to ndl-webos5\n");
    return "ndl-webos5";
}

// ── Reconnect decision ────────────────────────────────────────────────────────
// Give up after this many attempts in a row that never produced video.
// Before this cap existed the app retried forever, which looked like an
// endless "Connecting" / "Starting stream" cycle with no way out.
#define MAX_FAILED_ATTEMPTS 3

// Quit reasons where retrying cannot help — the PS5 has said no.
static bool is_permanent_failure(ChiakiQuitReason reason)
{
    switch (reason) {
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN:
    case CHIAKI_QUIT_REASON_CTRL_CONNECT_FAILED:
    case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED:
    case CHIAKI_QUIT_REASON_PSN_REGIST_FAILED:
        return true;
    default:
        return false;
    }
}

// Plain-language explanation shown on screen when we stop trying.
// The built-in font is ASCII only.
static void quit_reason_message(ChiakiQuitReason reason,
                                const char **title, const char **detail)
{
    switch (reason) {
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
        *title  = "PS5 is busy";
        *detail = "Remote Play is already in use by another device.\n"
                  "Close chiaki-ng or the PS Remote Play app on other devices,\n"
                  "wait a few seconds, then try again.";
        break;
    case CHIAKI_QUIT_REASON_CTRL_CONNECT_FAILED:
    case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED:
    case CHIAKI_QUIT_REASON_CTRL_UNKNOWN:
        *title  = "PS5 refused the login";
        *detail = "Usually another device is still connected - close it and retry.\n"
                  "If nothing else is connected, re-register the PS5 in chiaki-ng\n"
                  "and import a fresh export.";
        break;
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN:
        *title  = "PS5 ended the session";
        *detail = "Another device may have connected to the PS5.";
        break;
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
        *title  = "Remote Play version mismatch";
        *detail = "Update the PS5 system software, then try again.";
        break;
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH:
        *title  = "Remote Play crashed on the PS5";
        *detail = "Restart the PS5, then try again.";
        break;
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
        *title  = "Can't reach the PS5";
        *detail = "Check the IP address in the launcher, and that Remote Play is on:\n"
                  "PS5 Settings > System > Remote Play.";
        break;
    case CHIAKI_QUIT_REASON_PSN_REGIST_FAILED:
        *title  = "Registration rejected";
        *detail = "Re-register the PS5 in chiaki-ng and import a fresh export.";
        break;
    default:
        *title  = "Connection failed";
        *detail = "Couldn't start a stream after several tries.\n"
                  "Check that the PS5 is on and on the same network as the TV.";
        break;
    }
}

// Home (arrives as SDL_QUIT) closes the app.  Back / Escape on the remote —
// or Circle on the controller, which input.c turns into Escape outside a
// stream — goes back to the main menu.  Sets the matching flag; returns
// true if the event was either.
static bool handle_cancel_event(const SDL_Event *ev)
{
    if (ev->type == SDL_QUIT) {
        app_log_always("[APP] Home pressed - closing the app\n");
        g_should_exit = true;
        return true;
    }
    if (ev->type == SDL_KEYDOWN && ui_is_back_key(&ev->key.keysym)) {
        app_log_always("[APP] Back pressed - returning to the main menu\n");
        g_back_to_menu = true;
        return true;
    }
    return false;
}

// Keep the loading screen animated for `ms` while still listening for
// Back/Home.  Returns false if the user cancelled (g_should_exit or
// g_back_to_menu says which).
static bool wait_cancellable(Uint32 ms, const char *text)
{
    Uint32 end = SDL_GetTicks() + ms;
    SDL_Event ev;
    while (SDL_GetTicks() < end) {
        while (SDL_PollEvent(&ev)) {
            if (handle_cancel_event(&ev))
                return false;
        }
        ui_render_loading(g_renderer, text);
        SDL_RenderPresent(g_renderer);
        SDL_Delay(16);
    }
    return true;
}

// Keep calling draw() until any remote or controller button is pressed
// (or 2 minutes pass).
static void wait_any_key(void (*draw)(const void *), const void *ctx)
{
    SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
    Uint32 start = SDL_GetTicks();
    unsigned presses = input_button_presses(g_input_ctx);
    bool armed = false;
    SDL_Event ev;
    for (;;) {
        Uint32 now = SDL_GetTicks();
        if (now - start > 120000)
            break;

        // Ignore input for the first half second so a button that was
        // already held down doesn't dismiss the message instantly.
        if (!armed && now - start >= 500) {
            armed = true;
            presses = input_button_presses(g_input_ctx);
        }

        bool done = false;
        while (SDL_PollEvent(&ev)) {
            if (armed && (ev.type == SDL_QUIT || ev.type == SDL_KEYDOWN))
                done = true;
        }
        if (armed && input_button_presses(g_input_ctx) != presses)
            done = true;
        if (done)
            break;

        draw(ctx);
        SDL_RenderPresent(g_renderer);
        SDL_Delay(16);
    }

    // The button that closed the message may also have queued a menu key
    // (e.g. Cross -> Enter); drop it so the main screen doesn't act on it.
    SDL_Delay(50);
    SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYUP);
}

typedef struct { const char *title, *detail; } MessageText;

static void draw_message(const void *ctx)
{
    const MessageText *m = ctx;
    ui_render_message(g_renderer, m->title, m->detail);
}

// Show an explanation until any remote or controller button is pressed.
static void show_message_until_key(const char *title, const char *detail)
{
    app_log_always("[APP] Showing message: %s\n", title);
    MessageText m = { title, detail };
    wait_any_key(draw_message, &m);
}

// Is the PS5's Remote Play port accepting connections?  Waits up to timeout_ms.
static bool ps5_port_open(const struct sockaddr_in *sa, int timeout_ms)
{
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    if (probe < 0) {
        app_log("[WAKEUP] probe: socket() failed: %s\n", strerror(errno));
        return false;
    }
    int flags = fcntl(probe, F_GETFL, 0);
    fcntl(probe, F_SETFL, flags | O_NONBLOCK);

    bool open = false;
    int rc = connect(probe, (const struct sockaddr *)sa, sizeof(*sa));
    if (rc == 0) {
        open = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(probe, &wfds);
        struct timeval tv = { .tv_sec = timeout_ms / 1000,
                              .tv_usec = (timeout_ms % 1000) * 1000 };
        int sel = select(probe + 1, NULL, &wfds, NULL, &tv);
        if (sel > 0) {
            int err2 = 0;
            socklen_t len = sizeof(err2);
            getsockopt(probe, SOL_SOCKET, SO_ERROR, &err2, &len);
            if (err2 == 0)
                open = true;
            else
                app_log("[WAKEUP] probe: %s (errno=%d)\n",
                        err2 == ECONNREFUSED ? "ECONNREFUSED - PS5 NIC up, port 9295 closed"
                                             : strerror(err2), err2);
        } else if (sel == 0) {
            app_log("[WAKEUP] probe: select timeout - PS5 not yet reachable\n");
        } else {
            app_log("[WAKEUP] probe: select error: %s\n", strerror(errno));
        }
    } else {
        app_log("[WAKEUP] probe: connect immediate error: %s (errno=%d)\n",
                strerror(errno), errno);
    }
    close(probe);
    return open;
}

// ── Connection checklist ─────────────────────────────────────────────────────
// Every step of connecting is shown at once with what really happened, so a
// wrong address or a sleeping console is visible instead of a generic
// "Connecting...".  Each change is also logged as [CONNECT].

enum { STEP_FIND, STEP_WAKE, STEP_READY, STEP_SESSION, STEP_VIDEO, STEP_COUNT };

static UiStep g_steps[STEP_COUNT];
static char   g_steps_title[64];

static void steps_reset(int try_no)
{
    static const char *labels[STEP_COUNT] = {
        "Find PS5 on the network",
        "Wake PS5",
        "PS5 accepts Remote Play",
        "Log in to the PS5",
        "Receive video",
    };
    for (int i = 0; i < STEP_COUNT; i++) {
        g_steps[i].label = labels[i];
        g_steps[i].state = UI_STEP_PENDING;
        g_steps[i].detail[0] = '\0';
    }
    if (try_no > 1)
        snprintf(g_steps_title, sizeof(g_steps_title),
                 "Connecting to PS5 - try %d of %d", try_no, MAX_FAILED_ATTEMPTS);
    else
        snprintf(g_steps_title, sizeof(g_steps_title), "Connecting to PS5");
}

static void step_set(int i, UiStepState st, const char *fmt, ...)
{
    static const char *names[] = { "pending", "working", "done", "skipped",
                                   "warning", "FAILED" };
    char text[sizeof(g_steps[i].detail)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    // Log real changes only: a countdown "(12 s left)" at the end of the
    // text is redrawn every frame but not logged.
    size_t same = strcspn(text, "(");
    bool changed = g_steps[i].state != st ||
                   strncmp(g_steps[i].detail, text, same) != 0 ||
                   strcspn(g_steps[i].detail, "(") != same;
    g_steps[i].state = st;
    memcpy(g_steps[i].detail, text, sizeof(text));
    if (changed)
        app_log_always("[CONNECT] %s: %s - %s\n", g_steps[i].label,
                       names[st], g_steps[i].detail);
}

static void steps_draw(const char *footer)
{
    SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
    ui_render_steps(g_renderer, g_steps_title, g_steps, STEP_COUNT,
                    footer ? footer : "Back: cancel");
    SDL_RenderPresent(g_renderer);
}

// Handle pending Back/Home.  Returns false if the user cancelled.
static bool steps_poll(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev))
        if (handle_cancel_event(&ev))
            return false;
    return true;
}

// Keep the checklist on screen for `ms`.  Returns false if cancelled.
static bool steps_wait(Uint32 ms, const char *footer)
{
    Uint32 end = SDL_GetTicks() + ms;
    while ((int32_t)(end - SDL_GetTicks()) > 0) {
        if (!steps_poll())
            return false;
        steps_draw(footer);
        SDL_Delay(16);
    }
    return true;
}

static void draw_steps_footer(const void *footer)
{
    SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
    ui_render_steps(g_renderer, g_steps_title, g_steps, STEP_COUNT, footer);
}

// Final "it didn't work" screen: the checklist (so the failed step is
// visible) plus what to do about it, until any button is pressed.
static void steps_show_failure(const char *advice)
{
    char footer[512];
    snprintf(footer, sizeof(footer), "%s%sPress any button to go back to the menu",
             advice ? advice : "", advice && advice[0] ? "\n\n" : "");
    app_log_always("[CONNECT] Gave up: %s\n", advice ? advice : "");
    wait_any_key(draw_steps_footer, footer);
}

// Discovery answers are unauthenticated, so a new address is only used for
// this attempt; it's saved once the PS5 there accepts our login (which needs
// the registration key).  See connect_confirmed_host().
static bool g_host_unsaved = false;

static void adopt_host(AppConfig *cfg, ChiakiConnectInfo *info, const char *ip)
{
    char *h = strdup(ip);
    if (!h) return;
    free(cfg->host);
    cfg->host  = h;
    info->host = cfg->host;
    g_host_unsaved = true;
    app_log_always("[CONNECT] Trying PS5 address %s (saved once the login works)\n", h);
}

// Called once the PS5 accepted the login.
static void connect_confirmed_host(const AppConfig *cfg, const char *config_path)
{
    if (!g_host_unsaved) return;
    g_host_unsaved = false;
    bool saved = ui_write_host(config_path, cfg->host);
    app_log_always("[CONNECT] Login worked at %s - %s\n", cfg->host,
                   saved ? "saved to config.json" : "could NOT save config.json");
}

static bool host_sockaddr(const char *host, struct sockaddr_in *sa)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port   = htons(9295);
    return host && inet_pton(AF_INET, host, &sa->sin_addr) == 1;
}

// Steps 1-3: find the console, wake it if needed, wait for Remote Play.
// Returns 0 to go on with the session, -1 if the user cancelled, 1 if it
// can't work (the failed step says why).
static int connect_prepare(AppConfig *cfg, ChiakiConnectInfo *info, ChiakiLog *log)
{
    // ── 1. Find ────────────────────────────────────────────────────────────
    step_set(STEP_FIND, UI_STEP_ACTIVE, "Searching the local network...");
    steps_draw(NULL);
    PsDiscovery *disc = ps_discovery_start(log, cfg->ps5_mac);
    PsFound f;
    memset(&f, 0, sizeof(f));
    if (disc) {
        Uint32 end = SDL_GetTicks() + 3000;
        while ((int32_t)(end - SDL_GetTicks()) > 0) {
            if (!steps_poll()) { ps_discovery_stop(disc); return -1; }
            ps_discovery_get(disc, &f);
            if (f.found) break;
            steps_draw(NULL);
            SDL_Delay(16);
        }
    }

    bool have_host = cfg->host && cfg->host[0];
    // Without a saved MAC, an answer could be any PS5 (or anything spoofing
    // one): only use it when there is no saved address at all.
    if (f.found && !f.by_mac && have_host && strcmp(cfg->host, f.ip) != 0) {
        step_set(STEP_FIND, UI_STEP_WARN,
                 "A PS5 answered at %s, but no MAC is saved - using saved %s",
                 f.ip, cfg->host);
        memset(&f, 0, sizeof(f));
        f.others = 1;
    } else if (f.found) {
        const char *state = f.ready ? "awake" : f.standby ? "in rest mode" : "state unknown";
        if (!have_host || strcmp(cfg->host, f.ip) != 0) {
            char old[64];
            snprintf(old, sizeof(old), "%s", have_host ? cfg->host : "none");
            adopt_host(cfg, info, f.ip);
            step_set(STEP_FIND, UI_STEP_DONE, "\"%s\" at %s, %s (was %s)",
                     f.name, f.ip, state, old);
        } else {
            step_set(STEP_FIND, UI_STEP_DONE, "\"%s\" at %s, %s", f.name, f.ip, state);
        }
    } else if (!have_host) {
        step_set(STEP_FIND, UI_STEP_FAILED,
                 "No PS5 answered, and no IP address is saved");
        ps_discovery_stop(disc);
        return 1;
    } else if (!disc) {
        step_set(STEP_FIND, UI_STEP_WARN,
                 "Network search unavailable - using saved address %s", cfg->host);
    } else if (f.others) {
        step_set(STEP_FIND, UI_STEP_WARN,
                 "Only other consoles answered - trying saved address %s", cfg->host);
    } else {
        step_set(STEP_FIND, UI_STEP_WARN,
                 "No PS5 answered - trying saved address %s", cfg->host);
    }

    struct sockaddr_in sa;
    if (!host_sockaddr(cfg->host, &sa)) {
        step_set(STEP_FIND, UI_STEP_FAILED, "\"%s\" is not a valid IP address", cfg->host);
        ps_discovery_stop(disc);
        return 1;
    }

    // ── 2. Wake ────────────────────────────────────────────────────────────
    step_set(STEP_WAKE, UI_STEP_ACTIVE, "Checking whether it is awake...");
    steps_draw(NULL);
    if (ps5_port_open(&sa, 700)) {
        step_set(STEP_WAKE, UI_STEP_SKIPPED, "Already awake");
        step_set(STEP_READY, UI_STEP_DONE, "Remote Play is answering at %s", cfg->host);
        ps_discovery_stop(disc);
        return 0;
    }

    bool woke = false;
    if (f.found && f.ready) {
        step_set(STEP_WAKE, UI_STEP_SKIPPED, "Already awake");
    } else if (!cfg->wakeup) {
        step_set(STEP_WAKE, UI_STEP_SKIPPED, "Wake-up is turned off in the settings");
    } else {
        // Local wake-up first.  PSN wake-up opens its own Remote Play session
        // on the console, which then refuses ours ("already in use"), so it
        // is only a fallback when the local packet gets no reaction.
        do_wakeup(cfg, log);
        woke = true;
        step_set(STEP_WAKE, UI_STEP_DONE, "%s sent on the local network",
                 f.standby ? "In rest mode - wake-up" : "Wake-up");
    }
    bool   psn_left = woke && cfg->psn_refresh_token && cfg->psn_refresh_token[0];

    // ── 3. Wait for Remote Play ────────────────────────────────────────────
    int wait_ms = woke ? cfg->wakeup_delay_ms : 10000;
    if (wait_ms < 5000) wait_ms = 5000;
    Uint32 start       = SDL_GetTicks();
    Uint32 deadline    = start + (Uint32)wait_ms;
    Uint32 next_wakeup = start + 5000;
    Uint32 next_probe  = start;
    bool   ready = false;
    while ((int32_t)(deadline - SDL_GetTicks()) > 0) {
        if (!steps_poll()) { ps_discovery_stop(disc); return -1; }
        Uint32 now = SDL_GetTicks();
        int left_s = (int)((deadline - now + 999) / 1000);

        // The console may only answer the search once it wakes, possibly at
        // a new address.
        PsFound f2;
        ps_discovery_get(disc, &f2);
        if (f2.found && !f2.by_mac)
            f2.found = false;      // only the registered console counts here
        if (f2.found && strcmp(f2.ip, cfg->host) != 0) {
            char old[64];
            snprintf(old, sizeof(old), "%s", cfg->host);
            adopt_host(cfg, info, f2.ip);
            host_sockaddr(cfg->host, &sa);
            step_set(STEP_FIND, UI_STEP_DONE, "\"%s\" at %s (was %s)",
                     f2.name, f2.ip, old);
        } else if (f2.found && !f.found) {
            step_set(STEP_FIND, UI_STEP_DONE, "\"%s\" at %s", f2.name, f2.ip);
        }
        if (f2.found) f = f2;

        if (f.found && f.standby)
            step_set(STEP_READY, UI_STEP_ACTIVE, "PS5 is still in rest mode... (%d s left)", left_s);
        else if (f.found)
            step_set(STEP_READY, UI_STEP_ACTIVE, "PS5 is awake, waiting for Remote Play... (%d s left)", left_s);
        else
            step_set(STEP_READY, UI_STEP_ACTIVE, "No answer from %s yet... (%d s left)", cfg->host, left_s);

        if (woke && (int32_t)(now - next_wakeup) >= 0) {
            do_wakeup(cfg, log);
            next_wakeup = now + 5000;
        }
        // Still asleep 12 s after the local wake-up: try PSN once.
        if (psn_left && !f.ready && now - start >= 12000) {
            psn_left = false;
            do_psn_wakeup(cfg, log);
            step_set(STEP_WAKE, UI_STEP_DONE, "No reaction on the local network - wake-up sent through PSN");
        }
        if ((int32_t)(now - next_probe) >= 0) {
            steps_draw(NULL);
            if (ps5_port_open(&sa, 250)) { ready = true; break; }
            next_probe = SDL_GetTicks() + 500;
        }
        steps_draw(NULL);
        SDL_Delay(16);
    }
    ps_discovery_stop(disc);

    if (ready) {
        step_set(STEP_READY, UI_STEP_DONE, "Remote Play is answering at %s (after %.1f s)",
                 cfg->host, (SDL_GetTicks() - start) / 1000.0);
    } else if (f.found) {
        step_set(STEP_READY, UI_STEP_WARN,
                 "PS5 answered the search but not Remote Play - trying anyway");
    } else {
        step_set(STEP_READY, UI_STEP_WARN,
                 "Nothing answered at %s in %d s - trying anyway", cfg->host, wait_ms / 1000);
    }
    return 0;
}

// ── Stream settings from config ──────────────────────────────────────────────
static int codec_for_cfg(const AppConfig *cfg)
{
    bool force_h264    = cfg->video_codec && strcmp(cfg->video_codec, "h264") == 0;
    bool want_h265_hdr = cfg->video_codec && strcmp(cfg->video_codec, "h265_hdr") == 0;

    if (!cfg->ps5) {
        // PS4 sessions do not support HEVC/HDR in Chiaki; force H.264.
        if (want_h265_hdr)
            app_log_always("[APP] video_codec=h265_hdr requested but ps5=false - forcing H.264\n");
        return CHIAKI_CODEC_H264;
    }
    if (force_h264)    return CHIAKI_CODEC_H264;
    if (want_h265_hdr) return CHIAKI_CODEC_H265_HDR;
    return CHIAKI_CODEC_H265;
}

// Fill in everything chiaki needs to connect.  Rebuilt whenever the user
// comes back from the main screen, since they may have changed settings.
static bool build_connect_info(const AppConfig *cfg, int codec, ChiakiConnectInfo *info)
{
    memset(info, 0, sizeof(*info));
    info->host = cfg->host;
    info->ps5  = cfg->ps5;

    size_t decoded_len = sizeof(info->regist_key);
    if (!cfg->registered_key_b64 ||
        chiaki_base64_decode(cfg->registered_key_b64, strlen(cfg->registered_key_b64),
                             info->regist_key, &decoded_len) != CHIAKI_ERR_SUCCESS)
    {
        app_log_always("[APP] Failed to decode registered_key\n");
        return false;
    }
    decoded_len = sizeof(info->morning);
    if (!cfg->rp_key_b64 ||
        chiaki_base64_decode(cfg->rp_key_b64, strlen(cfg->rp_key_b64),
                             info->morning, &decoded_len) != CHIAKI_ERR_SUCCESS)
    {
        app_log_always("[APP] Failed to decode rp_key\n");
        return false;
    }
    uint8_t account_id_raw[8];
    decoded_len = sizeof(account_id_raw);
    if (!cfg->psn_account_id_b64 ||
        chiaki_base64_decode(cfg->psn_account_id_b64, strlen(cfg->psn_account_id_b64),
                             account_id_raw, &decoded_len) != CHIAKI_ERR_SUCCESS)
    {
        app_log_always("[APP] Failed to decode psn_account_id\n");
        return false;
    }
    memcpy(&info->psn_account_id, account_id_raw, sizeof(info->psn_account_id));

    info->video_profile.width   = cfg->video_width;
    info->video_profile.height  = cfg->video_height;
    info->video_profile.max_fps = cfg->video_fps;
    info->video_profile.bitrate = cfg->video_bitrate;
    info->video_profile.codec   = codec;
    return true;
}

// ── Main ──────────────────────────────────────────────────────────────────────

int main(int argc, char *argv[])
{
    // Disable core dumps — a crashing 1080p stream process can produce a
    // 400MB core file and quickly fill the TV's limited storage.
    { struct rlimit rl = {0, 0}; setrlimit(RLIMIT_CORE, &rl); }

    /* ===== REQUIRED WEBOS SS4S ENV SETUP ===== */
    chdir("/media/developer/apps/usr/palm/applications/org.homebrew.chiaki");
    setenv("SS4S_CONFIG_FILE", "./lib/ss4s_modules.ini", 1);
    // SS4S_MODULE is set after config load — auto-detection picks ndl-webos4 or ndl-webos5.
    setenv("SS4S_APP_ID",      "org.homebrew.chiaki",    1);
    /* ========================================= */

    // Open log unconditionally first — once cfg is loaded we'll close it
    // if logging=false. This lets us capture any early startup errors.
    g_log_file = fopen(LOG_PATH, "w");
    if (!g_log_file)
        g_log_file = fopen("/tmp/chiaki-debug.log", "w");

    // Stamp each launch clearly so we can count restarts in the log.
    {
        time_t t = time(NULL);
        char tbuf[64];
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", localtime(&t));
        app_log("\n\n========== NEW LAUNCH %s ==========\n", tbuf);
    }

    app_log("[APP] SS4S_MODULE=%s\n",      getenv("SS4S_MODULE"));
    app_log("[APP] SS4S_CONFIG_FILE=%s\n", getenv("SS4S_CONFIG_FILE"));
    app_log("[APP] SS4S_APP_ID=%s\n",      getenv("SS4S_APP_ID"));

    const char *config_path = CONFIG_PATH;
    if (argc > 1 && argv[1][0] != '{' && argv[1][0] != '\0')
        config_path = argv[1];

    app_log("[APP] config_path = %s\n", config_path);

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);


    // ── Load config ──────────────────────────────────────────────────────────
    AppConfig cfg;
    if (config_load(&cfg, config_path) != 0)
    {
        app_log("[APP] Failed to load config from %s\n", config_path);
        return 1;
    }
    // Honour log_level=0 (off): close the log file we opened early for startup errors.
    g_log_level = cfg.log_level;
    if (!cfg.log_level && g_log_file) {
        fclose(g_log_file);
        g_log_file = NULL;
    }

    app_log_always("[APP] Connecting to %s  ps5=%d  %dx%d@%dfps\n",
            cfg.host, cfg.ps5, cfg.video_width, cfg.video_height, cfg.video_fps);

    // ── SS4S module auto-detection ───────────────────────────────────────────
    // If config says "auto" (the default), detect the webOS version now and
    // replace with the appropriate module name before anything touches SS4S.
    if (cfg.ss4s_module && strcmp(cfg.ss4s_module, "auto") == 0) {
        free(cfg.ss4s_module);
        cfg.ss4s_module = strdup(detect_webos_ss4s_module());
    }
    // SS4S reads SS4S_MODULE from the environment internally — keep it in sync.
    setenv("SS4S_MODULE", cfg.ss4s_module, 1);
    app_log_always("[APP] SS4S module: %s\n", cfg.ss4s_module);

    // ── SSL / cURL init ──────────────────────────────────────────────────────
    curl_global_init(CURL_GLOBAL_DEFAULT);
    setup_ssl_ca_bundle();

    // ── SDL2 init ────────────────────────────────────────────────────────────
    // We use direct evdev + EVIOCGRAB for the gamepad (in input.c), so we
    // do NOT need SDL_INIT_GAMECONTROLLER.  The grab at the kernel level
    // prevents webOS from seeing B→Back / A→OK / Guide→Home at all.
    //
    // The TV keeps the remote's Back key for itself (and closes the app with
    // it) unless the app claims it before SDL starts.  Claimed, it arrives as
    // a key press: main menu on Back, as the rest of the app expects.
    SDL_SetHint("SDL_WEBOS_ACCESS_POLICY_KEYS_BACK", "true");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0)
    {
        app_log("[APP] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // NDL renders video on a hardware plane BELOW the app's GL surface.
    // To make the video visible we need our GL surface to be transparent.
    //
    // Strategy:
    //   1. Request an EGL surface with an 8-bit alpha channel BEFORE creating
    //      the window, so the webOS compositor allocates a compositable surface.
    //   2. Create a fullscreen OpenGL window (not SOFTWARE — that's always
    //      opaque on webOS because there is no compositor blending path).
    //   3. Each frame: clear to RGBA(0,0,0,0) and call SDL_RenderPresent so
    //      the compositor sees fresh transparent frames and keeps the app alive.
    //
    // Do NOT call SDL_HideWindow — webOS kills hidden-window processes.
    // Do NOT use SDL_RENDERER_SOFTWARE — can't composite-transparent on webOS.
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE,   8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE,  8);

    g_window = SDL_CreateWindow(
        "Chiaki",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        1920, 1080,
        SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);

    if (!g_window)
    {
        // Fallback: try without FULLSCREEN_DESKTOP in case the webOS SDL
        // build doesn't support that flag in combination with OpenGL.
        app_log("[APP] Fullscreen+GL window failed (%s), trying borderless\n",
                SDL_GetError());
        g_window = SDL_CreateWindow(
            "Chiaki",
            SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
            1920, 1080,
            SDL_WINDOW_OPENGL | SDL_WINDOW_BORDERLESS | SDL_WINDOW_SHOWN);
    }

    if (!g_window)
    {
        app_log("[APP] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    app_log("[APP] SDL window created OK\n");

    // We don't need SDL_SetWindowGrab for the gamepad because we use EVIOCGRAB
    // directly on the evdev fd in input.c.  Window grab is still useful to keep
    // the webOS compositor from stealing keyboard focus from the TV remote path.
    SDL_SetWindowGrab(g_window, SDL_TRUE);

    // Accelerated renderer — uses OpenGL ES on webOS, which respects the
    // EGL surface alpha channel we requested above.
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer)
    {
        app_log("[APP] Accelerated renderer failed (%s), trying software\n",
                SDL_GetError());
        g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!g_renderer)
    {
        app_log("[APP] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(g_window);
        SDL_Quit();
        return 1;
    }

    // Clear to fully transparent black immediately so the NDL plane is
    // visible as soon as the first frame is presented.
    SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 0);
    SDL_RenderClear(g_renderer);
    SDL_RenderPresent(g_renderer);

    SDL_ShowCursor(SDL_DISABLE);

    // ── Stats overlay state (toggled at runtime) ─────────────────────────────
    StatsOverlay stats_overlay;
    stats_overlay_init(&stats_overlay);


    // ── Chiaki logging ───────────────────────────────────────────────────────
    // Pass the configured bitmask so chiaki-ng itself filters at the source.
    ChiakiLog chiaki_log;
    chiaki_log_init(&chiaki_log, cfg.log_level, log_cb, NULL);

    // ── Gamepad input ─────────────────────────────────────────────────────
    // Started before the launcher so the controller can drive the menus
    // from the start.  The app takes exclusive control of the controller, so
    // webOS can't do it for us; input.c turns the D-pad / Cross / Circle into
    // arrow / Enter / Escape keys whenever no stream is running.
    InputContext *input_ctx = input_init();
    g_input_ctx = input_ctx;
    ui_set_input(input_ctx);

    // ── Launcher UI (shown on every launch) ───────────────────────────────

    app_log("[APP] Showing launcher UI\n");
    SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);  // opaque for UI
    SDL_RenderClear(g_renderer);
    SDL_RenderPresent(g_renderer);
    SDL_SetWindowSize(g_window, cfg.video_width, cfg.video_height);
    UIResult ui_result = ui_run_registration(g_renderer, &cfg, config_path, &chiaki_log);

    // Back to transparent so NDL plane shows through during stream
    SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 0);
    SDL_RenderClear(g_renderer);
    SDL_RenderPresent(g_renderer);

    if (ui_result != UI_RESULT_CONNECT)
    {
        app_log_always("[APP] Launcher dismissed - exiting\n");
        goto cleanup_sdl;
    }

    if (g_should_exit)
        goto cleanup_sdl;

    // ── SS4S init ─────────────────────────────────────────────────────────────
    app_log("[APP] Initialising SS4S (module: %s)\n", cfg.ss4s_module);
    SS4S_Config ss4s_cfg = {
        .audioDriver = cfg.ss4s_module,
        .videoDriver = cfg.ss4s_module,
    };
    SS4S_Init(argc, argv, &ss4s_cfg);
    SS4S_PostInit(argc, argv);

    SS4S_Player *ss4s_player = SS4S_PlayerOpen();
    if (!ss4s_player)
    {
        app_log("[APP] SS4S_PlayerOpen failed\n");
        goto cleanup_sdl;
    }
    SS4S_PlayerSetWaitAudioVideoReady(ss4s_player, true);
    SS4S_PlayerSetViewportSize(ss4s_player, cfg.video_width, cfg.video_height);

    // ── Exported window (webOS 5+) ─────────────────────────────────────────
    // On webOS 5+, NDL requires the app to pass its SDL window's native webOS
    // window ID to the NDL backend so that UMS (User Media Service) grants
    // foreground video-plane access.  Without this the video plane is either
    // not shown or gets background priority (black screen).
    //
    // SDL_GetWindowWMInfo() returns a webOS-specific SDL_SysWMinfo struct.
    // On the webosbrew SDL2 port, info.info.dummy (or a webOS-specific field)
    // may contain the exported window ID.  We pass it via the SS4S env var
    // that the NDL module reads, OR via a direct SS4S API if available.
    {
        SDL_SysWMinfo wm_info;
        SDL_VERSION(&wm_info.version);
        if (SDL_GetWindowWMInfo(g_window, &wm_info)) {
            app_log("[APP] SDL_GetWindowWMInfo OK — subsystem=%d\n",
                    (int)wm_info.subsystem);
            // On the webOS SDL2 build, the exported window ID is stored in
            // wm_info as a string pointer.  The field name varies by SDL build;
            // we log the raw bytes so we can identify it.
            app_log("[APP] WM info bytes (first 64): ");
            const unsigned char *raw = (const unsigned char *)&wm_info.info;
            for (int _i = 0; _i < 64 && _i < (int)sizeof(wm_info.info); _i++)
                app_log("%02x ", raw[_i]);
            app_log("\n");
        } else {
            app_log("[APP] SDL_GetWindowWMInfo FAILED: %s\n", SDL_GetError());
        }
    }
    app_log("[APP] SS4S player opened\n");

    // ── Video / Audio / Input init ────────────────────────────────────────────
    // Codec is used by both video_init (SS4S) and info.video_profile.codec (Chiaki).
    int requested_codec = codec_for_cfg(&cfg);

    app_log("[APP] Calling video_init...\n");
    VideoContext *video_ctx = video_init(ss4s_player, cfg.video_width, cfg.video_height, cfg.video_fps, requested_codec);
    if (!video_ctx)
    {
        app_log("[APP] video_init failed\n");
        SS4S_PlayerClose(ss4s_player);
        SS4S_Quit();
        goto cleanup_sdl;
    }
    app_log("[APP] video_init OK\n");

    AudioContext *audio_ctx = audio_init(ss4s_player);
    if (!audio_ctx)
    {
        app_log("[APP] audio_init failed\n");
        video_fini(video_ctx);
        SS4S_PlayerClose(ss4s_player);
        SS4S_Quit();
        goto cleanup_sdl;
    }
    app_log("[APP] audio_init OK\n");


    // ── Build connect info (reused across reconnects) ─────────────────────────
    ChiakiConnectInfo info;
    if (!build_connect_info(&cfg, requested_codec, &info))
        goto cleanup_session_ctx;

    // ── Session / reconnect loop ──────────────────────────────────────────────
    // We stay inside this loop until the user deliberately exits (Home button,
    // SIGTERM) or the PS5 requests a clean disconnect.  On network errors we
    // wait a few seconds and retry so webOS doesn't need to relaunch the app.
    int attempt = 0;
    int failed_attempts = 0;   // consecutive attempts that never showed video
    while (!g_should_exit)
    {
        attempt++;
        app_log_always("[APP] Session attempt %d - saved address %s\n", attempt,
                       cfg.host && cfg.host[0] ? cfg.host : "(none)");

        // Reset per-session flags before every attempt.
        g_session_ended = false;
        g_quit_reason   = CHIAKI_QUIT_REASON_NONE;
        g_ps5_sleeping  = false;
        g_back_to_menu  = false;
        g_have_video_frame = false;

        // Reset per-session stats counters
        stats_reset(&g_stream_stats);
        stats_set_video_format(&g_stream_stats, cfg.video_width, cfg.video_height, cfg.video_fps,
                             info.video_profile.codec);

        // Checklist: find the console (its address may have changed), wake
        // it if needed and wait until Remote Play answers.
        g_session_connected = false;
        g_host_unsaved = false;
        steps_reset(failed_attempts + 1);
        int prep = connect_prepare(&cfg, &info, &chiaki_log);
        if (prep < 0) {
            if (g_should_exit) break;
            goto back_to_launcher;
        }
        if (prep > 0) {
            steps_show_failure(cfg.host && cfg.host[0]
                ? "Check that the PS5 is on and on the same network as the TV."
                : "Turn the PS5 on, or enter its IP address on the main screen.");
            goto back_to_launcher;
        }

        // Tell the PS5 it's a DualSense (so it sends haptics and trigger
        // effects) only when we can drive one; other pads stay a DualShock 4.
        input_ds_allow(input_ctx, cfg.dualsense_effects);
        info.enable_dualsense = cfg.dualsense_effects && input_dualsense_connected(input_ctx);
        app_log_always("[APP] Controller type for the PS5: %s (DualSense effects setting: %s)\n",
                       info.enable_dualsense ? "DualSense" : "DualShock 4",
                       cfg.dualsense_effects ? "on" : "off");
        input_ds_reset(input_ctx);
        step_set(STEP_SESSION, UI_STEP_ACTIVE, "Logging in as %s...",
                 info.enable_dualsense ? "a DualSense" : "a DualShock 4");
        steps_draw(NULL);
        ChiakiErrorCode err = chiaki_session_init(&g_session, &info, &chiaki_log);
        if (err != CHIAKI_ERR_SUCCESS)
        {
            app_log_always("[APP] chiaki_session_init failed: %s\n", chiaki_error_string(err));
            step_set(STEP_SESSION, UI_STEP_FAILED, "Couldn't start a session: %s",
                     chiaki_error_string(err));
            if (++failed_attempts >= MAX_FAILED_ATTEMPTS)
            {
                steps_show_failure("Check that the PS5 is on and on the same network as the TV.");
                goto back_to_launcher;
            }
            if (!steps_wait(5000, "Trying again in a few seconds - Back: cancel")) {
                if (g_should_exit) break;
                goto back_to_launcher;
            }
            continue;
        }

        chiaki_session_set_event_cb(&g_session, session_event_cb, NULL);
        chiaki_session_set_video_sample_cb(&g_session,
            video_sample_cb, video_ctx);
        app_log("[APP] Video callback registered\n");

        ChiakiAudioSink audio_sink = audio_make_sink(audio_ctx);
        chiaki_session_set_audio_sink(&g_session, &audio_sink);
        if (info.enable_dualsense) {
            ChiakiAudioSink haptics_sink;
            memset(&haptics_sink, 0, sizeof(haptics_sink));
            haptics_sink.user = input_ctx;
            haptics_sink.frame_cb = haptics_frame_cb;
            chiaki_session_set_haptics_sink(&g_session, &haptics_sink);
        }
        app_log("[APP] Audio sink registered: header_cb=%p frame_cb=%p user=%p\n",
                (void *)audio_sink.header_cb,
                (void *)audio_sink.frame_cb,
                audio_sink.user);

        err = chiaki_session_start(&g_session);
        if (err != CHIAKI_ERR_SUCCESS)
        {
            app_log_always("[APP] chiaki_session_start failed: %s\n", chiaki_error_string(err));
            chiaki_session_fini(&g_session);
            step_set(STEP_SESSION, UI_STEP_FAILED, "Couldn't start a session: %s",
                     chiaki_error_string(err));
            if (++failed_attempts >= MAX_FAILED_ATTEMPTS)
            {
                steps_show_failure("Check that the PS5 is on and on the same network as the TV.");
                goto back_to_launcher;
            }
            if (!steps_wait(5000, "Trying again in a few seconds - Back: cancel")) {
                if (g_should_exit) break;
                goto back_to_launcher;
            }
            continue;
        }

        // Wire the evdev reader thread to this session so it can push
        // controller state updates. The reader thread was started in
        // input_init() and waits for a non-NULL session pointer.
        input_set_session(input_ctx, &g_session);
        app_log_always("[APP] Session started — entering event loop\n");

        // ── Per-session event loop ────────────────────────────────────────────
        SDL_Event ev;

        // Track when the first video frame arrives so we can show a
        // brief startup hint ("Press UP for stats overlay").
        uint32_t stream_start_ms = 0;
        uint32_t ds_notice_until = 0;   // "turn the controller off and on"

        while (!g_session_ended && !g_should_exit)
        {
            // Controller shortcut: L1+R1+L3+R3 → end stream, main menu.
            if (input_take_menu_request(input_ctx))
            {
                app_log_always("[APP] L1+R1+L3+R3 - ending stream, back to the main menu\n");
                g_back_to_menu  = true;
                g_session_ended = true;
                break;
            }

            if (input_ds_take_notice(input_ctx))
                ds_notice_until = SDL_GetTicks() + 12000;

            while (SDL_PollEvent(&ev))
            {
                if (ev.type == SDL_QUIT)
                {
                    // SDL_QUIT arrives when the user presses Home on webOS.
                    // Treat it as a deliberate exit — no reconnect.
                    app_log_always("[APP] SDL_QUIT received (Home, or the TV closing the app) - exiting\n");
                    g_should_exit   = true;
                    g_session_ended = true;
                    break;
                }
                // TV remote Back button → end the stream and show the main
                // menu (not forwarded to the PS5).  All gamepad buttons are
                // handled in input.c's evdev reader thread via EVIOCGRAB — the
                // system never sees them.
                if (ev.type == SDL_KEYDOWN && ui_is_back_key(&ev.key.keysym))
                {
                    app_log_always("[APP] Remote Back - ending stream, back to the main menu\n");
                    g_back_to_menu  = true;
                    g_session_ended = true;
                    break;
                }
                // ── Block TV remote navigation keys during streaming ─────────
                // During an active stream, the TV remote should not send any
                // input to the PS5 — only the gamepad (via evdev in input.c)
                // controls the console.  Remote keys we handle here:
                //   UP (short press) → toggle stats overlay
                //   All other nav keys → swallowed silently
                // Volume, Power, Mute are handled by webOS at the system level
                // and never arrive as SDL events.  Back and Home are handled
                // above before this block.
                if (g_have_video_frame && (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP))
                {
                    SDL_Keycode k = ev.key.keysym.sym;
                    bool is_up = (k == SDLK_UP || (int)k == 1073741906);    // WEBOS_KEY_UP

                    // Block ALL remote directional / navigation keys from
                    // reaching the PS5.  Gamepad D-pad is handled exclusively
                    // through the evdev reader thread in input.c.
                    bool is_remote_nav = is_up
                        || k == SDLK_DOWN   || (int)k == 1073741905   // WEBOS_KEY_DOWN
                        || k == SDLK_LEFT   || (int)k == 1073741904   // WEBOS_KEY_LEFT
                        || k == SDLK_RIGHT  || (int)k == 1073741903   // WEBOS_KEY_RIGHT
                        || k == SDLK_RETURN || (int)k == 1073741912   // WEBOS_KEY_ENTER / OK
                        || (int)k == 1073742093                        // WEBOS_KEY_RED
                        || (int)k == 1073742089                        // WEBOS_KEY_GREEN
                        || (int)k == 1073742090                        // WEBOS_KEY_YELLOW
                        || (int)k == 1073742091;                       // WEBOS_KEY_BLUE

                    if (is_remote_nav)
                    {
                        // Toggle stats overlay on short press of UP (KEYDOWN, no repeat)
                        if (is_up && ev.type == SDL_KEYDOWN && !ev.key.repeat)
                        {
                            stats_overlay_toggle(&stats_overlay);
                            app_log_always("[UI] Stats overlay %s (UP to toggle)\n",
                                           stats_overlay.enabled ? "ON" : "OFF");
                        }
                        // Swallow all remote nav keys — don't forward to PS5
                        continue;
                    }
                }
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat)
                    app_log("[KEY] Remote key during stream: sym=%d scancode=%d\n",
                            (int)ev.key.keysym.sym, (int)ev.key.keysym.scancode);
                input_handle_event(&ev, input_ctx, &g_session);
            }

            // While we're waiting for the first video sample, show an opaque
            // loading screen. Once video starts, switch back to transparent
            // frames so the NDL plane underneath shows through.
            if (!g_have_video_frame)
            {
                if (g_session_connected && g_steps[STEP_SESSION].state != UI_STEP_DONE) {
                    step_set(STEP_SESSION, UI_STEP_DONE, "Logged in");
                    connect_confirmed_host(&cfg, config_path);
                    step_set(STEP_VIDEO, UI_STEP_ACTIVE, "Waiting for the first picture...");
                }
                steps_draw(NULL);
                SDL_Delay(16);
            }
            else
            {
                // Capture the moment the first video frame appeared.
                if (stream_start_ms == 0)
                    stream_start_ms = SDL_GetTicks();

                // Present a transparent frame each tick.
                // This does two things: (1) keeps the webOS compositor seeing
                // active frame production so it won't terminate the app for
                // inactivity, and (2) ensures the NDL video plane underneath
                // is composited and visible on screen.
                SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
                SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 0);
                SDL_RenderClear(g_renderer);

                // Update + draw stats overlay (if enabled)
                if (stats_overlay.enabled)
                {
                    int lat_us = 0;
                    if (SS4S_PlayerGetVideoLatency(ss4s_player, 1000000, &lat_us))
                        atomic_store_explicit(&g_stream_stats.video_latency_ms,
                                             (lat_us + 500) / 1000,
                                             memory_order_relaxed);
                    else
                        atomic_store_explicit(&g_stream_stats.video_latency_ms, -1, memory_order_relaxed);
                }
                stats_overlay_update(&stats_overlay, &g_stream_stats, SDL_GetTicks());
                if (stats_overlay.enabled)
                    ui_render_stats_overlay(g_renderer, stats_overlay.text);

                // Show a brief startup hint for 6 seconds (with 1s fade-out)
                // so users know they can press UP for the stats overlay.
                // Skip the hint if the stats overlay is already visible.
                if (!stats_overlay.enabled && stream_start_ms != 0)
                {
                    const uint32_t hint_duration_ms = 6000;
                    const uint32_t fade_ms = 1000;
                    uint32_t elapsed = (uint32_t)(SDL_GetTicks() - stream_start_ms);
                    if (elapsed < hint_duration_ms)
                    {
                        float opacity = 1.0f;
                        if (elapsed > hint_duration_ms - fade_ms)
                            opacity = (float)(hint_duration_ms - elapsed) / (float)fade_ms;
                        ui_render_hint(g_renderer, "UP: stream stats   Back or L1+R1+L3+R3: main menu", opacity);
                    }
                }

                if (ds_notice_until && (int32_t)(ds_notice_until - SDL_GetTicks()) > 0)
                    ui_render_hint(g_renderer,
                        "Controller effects are off: turn the controller off and on to use it again",
                        1.0f);

                SDL_RenderPresent(g_renderer);
                SDL_Delay(4);   // ~250Hz loop; keeps compositor alive without adding input latency
            }
        }

        // ── Session teardown ──────────────────────────────────────────────────
        // Only send the sleep command if WE are the one exiting (Home button etc).
        // If the PS5 itself went to Rest Mode, it already sent the goodbye — skip it.
        if (cfg.sleep_on_exit && g_should_exit
            && !g_ps5_sleeping)
        {
            app_log("[APP] Sending PS5 to rest mode\n");
            chiaki_session_goto_bed(&g_session);
            SDL_Delay(500);
        }

        // Detach session from evdev reader before tearing down the session.
        input_set_session(input_ctx, NULL);
        app_log_always("[APP] Stopping session (reason=%d)\n", (int)g_quit_reason);
        chiaki_session_stop(&g_session);
        chiaki_session_join(&g_session);
        chiaki_session_fini(&g_session);
        input_ds_reset(input_ctx);   // loosen triggers, stop rumble

        // ── Reconnect decision ────────────────────────────────────────────────
        // The player chose to leave the stream: straight to the main menu.
        if (!g_should_exit && g_back_to_menu)
            goto back_to_launcher;

        // User quit, deliberate stop, or PS5 went to Rest Mode: just leave.
        if (g_should_exit || g_ps5_sleeping ||
            g_quit_reason == CHIAKI_QUIT_REASON_STOPPED)
            break;

        // A stream that was running and then dropped is worth retrying;
        // a connection that never got as far as video counts as a failure.
        if (g_have_video_frame)
            failed_attempts = 0;
        else
            failed_attempts++;

        const char *why_title, *why_detail;
        quit_reason_message(g_quit_reason, &why_title, &why_detail);
        if (!g_have_video_frame) {
            // Mark where it stopped on the checklist.
            int at = g_session_connected ? STEP_VIDEO : STEP_SESSION;
            step_set(at, UI_STEP_FAILED, "%s (%s)", why_title,
                     chiaki_quit_reason_string(g_quit_reason));
        }

        if (is_permanent_failure(g_quit_reason) ||
            failed_attempts >= MAX_FAILED_ATTEMPTS)
        {
            if (g_have_video_frame)
                show_message_until_key(why_title, why_detail);
            else
                steps_show_failure(why_detail);
            goto back_to_launcher;
        }

        app_log_always("[APP] Session ended (%s) - retrying in 4s (failed attempts: %d/%d)\n",
                       chiaki_quit_reason_string(g_quit_reason),
                       failed_attempts, MAX_FAILED_ATTEMPTS);
        if (!g_have_video_frame) {
            if (!steps_wait(4000, "Trying again in a few seconds - Back: cancel")) {
                if (g_should_exit) break;
                goto back_to_launcher;
            }
            continue;
        }
        if (!wait_cancellable(4000, "Reconnecting")) {
            if (g_should_exit) break;
            goto back_to_launcher;
        }
        continue;

    back_to_launcher:
        // After a connection error, show the main screen again (instead of
        // closing the app) so the user can change settings or just retry.
        app_log_always("[APP] Returning to the main screen\n");
        g_back_to_menu = false;
        (void)input_take_menu_request(input_ctx);   // drop a stale shortcut
        SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYUP);
        SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);  // opaque for UI
        SDL_RenderClear(g_renderer);
        SDL_RenderPresent(g_renderer);
        ui_result = ui_run_registration(g_renderer, &cfg, config_path, &chiaki_log);

        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 0);    // transparent for video
        SDL_RenderClear(g_renderer);
        SDL_RenderPresent(g_renderer);

        if (ui_result != UI_RESULT_CONNECT || g_should_exit) {
            app_log_always("[APP] Main screen closed - exiting\n");
            break;
        }

        // Settings may have changed on the main screen: reopen the video
        // decoder for the new resolution/codec and rebuild connect info.
        requested_codec = codec_for_cfg(&cfg);
        video_fini(video_ctx);
        video_ctx = video_init(ss4s_player, cfg.video_width, cfg.video_height,
                               cfg.video_fps, requested_codec);
        if (!video_ctx) {
            app_log_always("[APP] video_init failed after returning to the main screen\n");
            break;
        }
        SS4S_PlayerSetViewportSize(ss4s_player, cfg.video_width, cfg.video_height);
        if (!build_connect_info(&cfg, requested_codec, &info))
            break;
        attempt = 0;          // wake the console again if needed
        failed_attempts = 0;
    }

cleanup_session_ctx:
    audio_fini(audio_ctx);
    video_fini(video_ctx);
    SS4S_PlayerClose(ss4s_player);
    SS4S_Quit();

cleanup_sdl:
    input_fini(input_ctx);
    g_input_ctx = NULL;
    ui_set_input(NULL);
    SDL_DestroyRenderer(g_renderer);
    SDL_DestroyWindow(g_window);
    SDL_Quit();

    config_free(&cfg);
    curl_global_cleanup();
    if (g_log_file) fclose(g_log_file);
    return 0;
}
