/*
 * kamera_gui.c — prosty podgląd 8 kamer Hikvision w C (SDL2 + FFmpeg).
 *
 * Czyta dane NVR z ~/.config/nvr-viewer/config.json (albo --config PLIK),
 * otwiera połączenia RTSP do kanałów i wyświetla obraz w oknie SDL2.
 *
 * Klawisze:
 *   zębatka  wybór kamer w prawym górnym rogu (liczba okien ustala się sama)
 *   K        to samo co zębatka (skrót klawiszowy)
 *   klik     powiększenie klikniętej kamery / powrót do siatki
 *   przeciągnięcie kafelka na inny kafelek — zamiana kamer miejscami
 *   Esc      powrót do siatki (albo wyjście, gdy już jesteś w siatce)
 *   F11      pełny ekran / okno
 *   H        pokaż/ukryj pomoc
 *   C        okno adresu i logowania (albo --ask przy starcie)
 *   Q        wyjście
 *
 * Program nie zapisuje obrazu na dysk (poza jawnym --snapshot) i nie
 * wypisuje hasła NVR. Hasło trafia tylko do wewnętrznego adresu RTSP
 * przekazywanego FFmpeg.
 */

#define _POSIX_C_SOURCE 200809L
#define SDL_MAIN_HANDLED

#include <SDL2/SDL.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pwd.h>

#include "sha256.h"

#define MAX_CHANNELS 32
#define MAX_HOST 128
#define MAX_USER 128
#define MAX_PASS 256
#define CAM_COUNT 8

/* ------------------------------------------------------------------ */
/* Konfiguracja (ten sam format config.json co kamera.c)                */
/* ------------------------------------------------------------------ */

typedef struct {
    char host[MAX_HOST];
    int port;
    char username[MAX_USER];
    char password[MAX_PASS];
    int channels[MAX_CHANNELS];
    int channel_count;
} Config;

enum {
    FORM_HOST = 0,
    FORM_PORT,
    FORM_USER,
    FORM_PASS,
    FORM_CONNECT,
    FORM_CANCEL,
    FORM_COUNT
};

typedef struct {
    int present;
    char host[MAX_HOST];
    int port;
    char username[MAX_USER];
    char password[MAX_PASS];
    int channels[CAM_COUNT];
    int channels_present;
} SavedSettings;

typedef struct {
    char host[MAX_HOST];
    char port[8];
    char username[MAX_USER];
    char password[MAX_PASS];
    int channels[CAM_COUNT];
    int focus;
    int password_replace;
    int show_password;
    char error[160];
} ConnectionForm;

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} Json;

static void json_skip_ws(Json *j)
{
    while (j->pos < j->len && (unsigned char)j->s[j->pos] <= ' ') {
        j->pos++;
    }
}

static int json_hex4(Json *j, unsigned *out)
{
    unsigned value = 0;
    if (j->pos + 4 > j->len) {
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)j->s[j->pos++];
        value <<= 4;
        if (c >= '0' && c <= '9') {
            value |= (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value |= (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            value |= (unsigned)(c - 'A' + 10);
        } else {
            return -1;
        }
    }
    *out = value;
    return 0;
}

static void json_put_utf8(char *out, size_t outsz, size_t *used, unsigned cp)
{
    if (out == NULL || outsz == 0) {
        return;
    }
    unsigned char bytes[4];
    size_t n;
    if (cp <= 0x7F) {
        bytes[0] = (unsigned char)cp;
        n = 1;
    } else if (cp <= 0x7FF) {
        bytes[0] = (unsigned char)(0xC0 | (cp >> 6));
        bytes[1] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp <= 0xFFFF) {
        bytes[0] = (unsigned char)(0xE0 | (cp >> 12));
        bytes[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        bytes[2] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        bytes[0] = (unsigned char)(0xF0 | (cp >> 18));
        bytes[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        bytes[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        bytes[3] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    for (size_t i = 0; i < n; i++) {
        if (*used + 1 < outsz) {
            out[*used] = (char)bytes[i];
        }
        (*used)++;
    }
}

static int json_parse_string(Json *j, char *out, size_t outsz)
{
    json_skip_ws(j);
    if (j->pos >= j->len || j->s[j->pos] != '"') {
        return -1;
    }
    j->pos++;
    size_t used = 0;
    while (j->pos < j->len) {
        unsigned char c = (unsigned char)j->s[j->pos++];
        if (c == '"') {
            if (out != NULL && outsz > 0) {
                out[used < outsz ? used : outsz - 1] = '\0';
            }
            return 0;
        }
        if (c == '\\') {
            if (j->pos >= j->len) {
                return -1;
            }
            unsigned char e = (unsigned char)j->s[j->pos++];
            char plain = '\0';
            switch (e) {
            case '"': plain = '"'; break;
            case '\\': plain = '\\'; break;
            case '/': plain = '/'; break;
            case 'b': plain = '\b'; break;
            case 'f': plain = '\f'; break;
            case 'n': plain = '\n'; break;
            case 'r': plain = '\r'; break;
            case 't': plain = '\t'; break;
            case 'u': {
                unsigned cp = 0;
                if (json_hex4(j, &cp) != 0) {
                    return -1;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (j->pos + 6 <= j->len &&
                        j->s[j->pos] == '\\' && j->s[j->pos + 1] == 'u') {
                        size_t save = j->pos;
                        j->pos += 2;
                        unsigned low = 0;
                        if (json_hex4(j, &low) == 0 &&
                            low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            j->pos = save;
                        }
                    }
                }
                json_put_utf8(out, outsz, &used, cp);
                continue;
            }
            default:
                return -1;
            }
            if (out != NULL && outsz > 0) {
                if (used + 1 < outsz) {
                    out[used] = plain;
                }
                used++;
            }
            continue;
        }
        if (c < 0x20) {
            return -1;
        }
        if (out != NULL && outsz > 0) {
            if (used + 1 < outsz) {
                out[used] = (char)c;
            }
            used++;
        }
    }
    return -1;
}

static int json_parse_int(Json *j, long *out)
{
    json_skip_ws(j);
    if (j->pos >= j->len) {
        return -1;
    }
    size_t start = j->pos;
    if (j->s[j->pos] == '-') {
        j->pos++;
    }
    size_t digits = 0;
    while (j->pos < j->len && isdigit((unsigned char)j->s[j->pos])) {
        j->pos++;
        digits++;
    }
    if (digits == 0) {
        j->pos = start;
        return -1;
    }
    char buf[32];
    size_t n = j->pos - start;
    if (n >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, j->s + start, n);
    buf[n] = '\0';
    *out = strtol(buf, NULL, 10);
    return 0;
}

static int json_skip_value(Json *j);

static int json_skip_object(Json *j)
{
    j->pos++;
    json_skip_ws(j);
    if (j->pos < j->len && j->s[j->pos] == '}') {
        j->pos++;
        return 0;
    }
    for (;;) {
        if (json_parse_string(j, NULL, 0) != 0) {
            return -1;
        }
        json_skip_ws(j);
        if (j->pos >= j->len || j->s[j->pos] != ':') {
            return -1;
        }
        j->pos++;
        if (json_skip_value(j) != 0) {
            return -1;
        }
        json_skip_ws(j);
        if (j->pos >= j->len) {
            return -1;
        }
        if (j->s[j->pos] == ',') {
            j->pos++;
            continue;
        }
        if (j->s[j->pos] == '}') {
            j->pos++;
            return 0;
        }
        return -1;
    }
}

static int json_skip_array(Json *j)
{
    j->pos++;
    json_skip_ws(j);
    if (j->pos < j->len && j->s[j->pos] == ']') {
        j->pos++;
        return 0;
    }
    for (;;) {
        if (json_skip_value(j) != 0) {
            return -1;
        }
        json_skip_ws(j);
        if (j->pos >= j->len) {
            return -1;
        }
        if (j->s[j->pos] == ',') {
            j->pos++;
            continue;
        }
        if (j->s[j->pos] == ']') {
            j->pos++;
            return 0;
        }
        return -1;
    }
}

static int json_skip_value(Json *j)
{
    json_skip_ws(j);
    if (j->pos >= j->len) {
        return -1;
    }
    char c = j->s[j->pos];
    if (c == '"') {
        return json_parse_string(j, NULL, 0);
    }
    if (c == '{') {
        return json_skip_object(j);
    }
    if (c == '[') {
        return json_skip_array(j);
    }
    if (c == '-' || isdigit((unsigned char)c)) {
        long ignored;
        return json_parse_int(j, &ignored);
    }
    if (j->pos + 4 <= j->len && memcmp(j->s + j->pos, "true", 4) == 0) {
        j->pos += 4;
        return 0;
    }
    if (j->pos + 5 <= j->len && memcmp(j->s + j->pos, "false", 5) == 0) {
        j->pos += 5;
        return 0;
    }
    if (j->pos + 4 <= j->len && memcmp(j->s + j->pos, "null", 4) == 0) {
        j->pos += 4;
        return 0;
    }
    return -1;
}

static void config_add_channel(Config *cfg, int channel)
{
    if (channel < 1 || channel > 99) {
        return;
    }
    for (int i = 0; i < cfg->channel_count; i++) {
        if (cfg->channels[i] == channel) {
            return;
        }
    }
    if (cfg->channel_count < MAX_CHANNELS) {
        cfg->channels[cfg->channel_count++] = channel;
    }
}

static void parse_channels_string(const char *text, Config *cfg)
{
    const char *p = text;
    while (*p != '\0') {
        while (*p == ',' || *p == ';' || isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char *end = NULL;
        long a = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        p = end;
        if (*p == '-') {
            p++;
            long b = strtol(p, &end, 10);
            if (end == p) {
                break;
            }
            p = end;
            if (a <= b && b - a <= 99) {
                for (long ch = a; ch <= b; ch++) {
                    config_add_channel(cfg, (int)ch);
                }
            }
        } else {
            config_add_channel(cfg, (int)a);
        }
    }
}

static int parse_channels_value(Json *j, Config *cfg)
{
    json_skip_ws(j);
    if (j->pos >= j->len) {
        return -1;
    }
    if (j->s[j->pos] == '[') {
        j->pos++;
        json_skip_ws(j);
        if (j->pos < j->len && j->s[j->pos] == ']') {
            j->pos++;
            return 0;
        }
        for (;;) {
            json_skip_ws(j);
            if (j->pos < j->len && j->s[j->pos] == '"') {
                char item[64];
                if (json_parse_string(j, item, sizeof(item)) != 0) {
                    return -1;
                }
                parse_channels_string(item, cfg);
            } else {
                long value;
                if (json_parse_int(j, &value) != 0) {
                    return -1;
                }
                config_add_channel(cfg, (int)value);
            }
            json_skip_ws(j);
            if (j->pos >= j->len) {
                return -1;
            }
            if (j->s[j->pos] == ',') {
                j->pos++;
                continue;
            }
            if (j->s[j->pos] == ']') {
                j->pos++;
                return 0;
            }
            return -1;
        }
    }
    if (j->s[j->pos] == '"') {
        char value[256];
        if (json_parse_string(j, value, sizeof(value)) != 0) {
            return -1;
        }
        parse_channels_string(value, cfg);
        return 0;
    }
    return json_skip_value(j);
}

static int parse_config_json(const char *text, size_t len, Config *cfg)
{
    Json j = { text, len, 0 };
    json_skip_ws(&j);
    if (j.pos >= j.len || j.s[j.pos] != '{') {
        return -1;
    }
    j.pos++;
    json_skip_ws(&j);
    if (j.pos < j.len && j.s[j.pos] == '}') {
        return -1;
    }
    for (;;) {
        char key[64];
        if (json_parse_string(&j, key, sizeof(key)) != 0) {
            return -1;
        }
        json_skip_ws(&j);
        if (j.pos >= j.len || j.s[j.pos] != ':') {
            return -1;
        }
        j.pos++;
        if (strcmp(key, "host") == 0) {
            if (json_parse_string(&j, cfg->host, sizeof(cfg->host)) != 0) {
                return -1;
            }
        } else if (strcmp(key, "port") == 0) {
            long value = 0;
            if (json_parse_int(&j, &value) != 0) {
                return -1;
            }
            if (value >= 1 && value <= 65535) {
                cfg->port = (int)value;
            }
        } else if (strcmp(key, "username") == 0) {
            if (json_parse_string(&j, cfg->username, sizeof(cfg->username)) != 0) {
                return -1;
            }
        } else if (strcmp(key, "password") == 0) {
            if (json_parse_string(&j, cfg->password, sizeof(cfg->password)) != 0) {
                return -1;
            }
        } else if (strcmp(key, "channels") == 0) {
            if (parse_channels_value(&j, cfg) != 0) {
                return -1;
            }
        } else {
            if (json_skip_value(&j) != 0) {
                return -1;
            }
        }
        json_skip_ws(&j);
        if (j.pos >= j.len) {
            return -1;
        }
        if (j.s[j.pos] == ',') {
            j.pos++;
            continue;
        }
        if (j.s[j.pos] == '}') {
            j.pos++;
            return 0;
        }
        return -1;
    }
}

static int load_config(const char *path, Config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = 554;

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "BŁĄD: nie mogę otworzyć pliku konfiguracji: %s (%s)\n",
                path, strerror(errno));
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fprintf(stderr, "BŁĄD: nie mogę odczytać pliku konfiguracji: %s\n", path);
        return -1;
    }
    long size = ftell(f);
    if (size <= 0 || size > 4 * 1024 * 1024) {
        fclose(f);
        fprintf(stderr, "BŁĄD: nieprawidłowy rozmiar pliku konfiguracji: %s\n", path);
        return -1;
    }
    rewind(f);
    char *buf = malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(f);
        fprintf(stderr, "BŁĄD: brak pamięci.\n");
        return -1;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        fprintf(stderr, "BŁĄD: nie udało się odczytać całego pliku konfiguracji.\n");
        return -1;
    }
    buf[got] = '\0';

    int rc = parse_config_json(buf, got, cfg);
    free(buf);
    if (rc != 0) {
        fprintf(stderr, "BŁĄD: plik %s nie jest poprawnym plikiem konfiguracji JSON.\n", path);
        return -1;
    }
    if (cfg->host[0] == '\0') {
        fprintf(stderr, "BŁĄD: w konfiguracji brakuje pola \"host\" (adres NVR).\n");
        return -1;
    }
    if (cfg->username[0] == '\0') {
        fprintf(stderr, "BŁĄD: w konfiguracji brakuje pola \"username\" (użytkownik NVR).\n");
        return -1;
    }
    if (cfg->channel_count == 0) {
        for (int ch = 1; ch <= CAM_COUNT; ch++) {
            config_add_channel(cfg, ch);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Kamery i wątki dekodujące                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int channel;
    char host[MAX_HOST];
    int port;
    char username[MAX_USER];
    char password[MAX_PASS];
    char suffix[4];
    int timeout_sec;

    pthread_t thread;
    pthread_mutex_t lock;
    uint8_t *rgb;
    size_t rgb_cap;
    int width;
    int height;
    int has_frame;
    unsigned long long seq;
    int connected;
    char status[160];
    atomic_int state; /* 0 = nieaktywna, 1 = łączenie, 2 = połączona, 3 = błąd */
    atomic_int stop;
} Camera;

static void secure_zero(void *ptr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Ustawienia GUI: hasło ukryte w osobnym pliku kamera-gui.json (0600). */
/* Szyfrogram to odwracalne zamaskowanie (XOR strumieniem z SHA-256),  */
/* żeby nie dało się go przeczytać w edytorze; nie jest to mocne       */
/* szyfrowanie — klucz musi być w programie, by móc się zalogować.     */
/* Plik KVision config.json pozostaje nietknięty.                      */
/* ------------------------------------------------------------------ */

static int json_lookup_string(const char *text, size_t len, const char *key,
                              char *out, size_t outsz)
{
    Json j = { text, len, 0 };
    json_skip_ws(&j);
    if (j.pos >= j.len || j.s[j.pos] != '{') {
        return -1;
    }
    j.pos++;
    for (;;) {
        json_skip_ws(&j);
        if (j.pos >= j.len || j.s[j.pos] == '}') {
            return -1;
        }
        char name[64];
        if (json_parse_string(&j, name, sizeof(name)) != 0) {
            return -1;
        }
        json_skip_ws(&j);
        if (j.pos >= j.len || j.s[j.pos] != ':') {
            return -1;
        }
        j.pos++;
        json_skip_ws(&j);
        if (strcmp(name, key) == 0) {
            if (j.pos >= j.len || j.s[j.pos] != '"') {
                return -1;
            }
            return json_parse_string(&j, out, outsz);
        }
        if (json_skip_value(&j) != 0) {
            return -1;
        }
        json_skip_ws(&j);
        if (j.pos < j.len && j.s[j.pos] == ',') {
            j.pos++;
            continue;
        }
        return -1;
    }
}

/* Zwraca: 1 = znaleziono poprawna liste kamer, 0 = brak klucza, -1 = blad. */
static int json_lookup_channels(const char *text, size_t len,
                                int out[CAM_COUNT])
{
    Json j = { text, len, 0 };
    json_skip_ws(&j);
    if (j.pos >= j.len || j.s[j.pos] != '{') {
        return -1;
    }
    j.pos++;
    for (;;) {
        json_skip_ws(&j);
        if (j.pos >= j.len || j.s[j.pos] == '}') {
            return 0;
        }
        char name[64];
        if (json_parse_string(&j, name, sizeof(name)) != 0) {
            return -1;
        }
        json_skip_ws(&j);
        if (j.pos >= j.len || j.s[j.pos] != ':') {
            return -1;
        }
        j.pos++;
        json_skip_ws(&j);
        if (strcmp(name, "channels") != 0) {
            if (json_skip_value(&j) != 0) {
                return -1;
            }
            json_skip_ws(&j);
            if (j.pos < j.len && j.s[j.pos] == ',') {
                j.pos++;
                continue;
            }
            if (j.pos < j.len && j.s[j.pos] == '}') {
                return 0;
            }
            return -1;
        }
        if (j.pos >= j.len || j.s[j.pos] != '[') {
            return -1;
        }
        j.pos++;
        memset(out, 0, CAM_COUNT * sizeof(int));
        int any = 0;
        json_skip_ws(&j);
        if (j.pos < j.len && j.s[j.pos] == ']') {
            return -1;
        }
        for (;;) {
            long value = 0;
            if (json_parse_int(&j, &value) != 0) {
                return -1;
            }
            if (value < 1 || value > CAM_COUNT) {
                return -1;
            }
            out[value - 1] = 1;
            any = 1;
            json_skip_ws(&j);
            if (j.pos < j.len && j.s[j.pos] == ',') {
                j.pos++;
                continue;
            }
            if (j.pos < j.len && j.s[j.pos] == ']') {
                j.pos++;
                break;
            }
            return -1;
        }
        return any ? 1 : -1;
    }
}

static const char SETTINGS_KEY[] =
    "kamera-gui-nvr-c/1 lokalne ukrycie hasla";

static int hex_nibble(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

static void make_nonce(unsigned char nonce[8])
{
    FILE *f = fopen("/dev/urandom", "rb");
    if (f != NULL) {
        size_t got = fread(nonce, 1, 8, f);
        fclose(f);
        if (got == 8) {
            return;
        }
    }
    uint64_t seed = (uint64_t)time(NULL) ^
                    ((uint64_t)getpid() << 32) ^ (uint64_t)clock();
    for (int i = 0; i < 8; i++) {
        nonce[i] = (uint8_t)(seed >> (i * 8));
    }
}

static void gui_xor_stream(const unsigned char nonce[8],
                           const unsigned char *in, size_t len,
                           unsigned char *out)
{
    uint32_t counter = 0;
    size_t pos = 0;
    while (pos < len) {
        Sha256 ctx;
        uint8_t block[32];
        unsigned char ctr[4];
        ctr[0] = (unsigned char)(counter & 0xffu);
        ctr[1] = (unsigned char)((counter >> 8) & 0xffu);
        ctr[2] = (unsigned char)((counter >> 16) & 0xffu);
        ctr[3] = (unsigned char)((counter >> 24) & 0xffu);
        sha256_init(&ctx);
        sha256_update(&ctx, SETTINGS_KEY, strlen(SETTINGS_KEY));
        sha256_update(&ctx, nonce, 8);
        sha256_update(&ctx, ctr, sizeof(ctr));
        sha256_final(&ctx, block);
        for (size_t i = 0; i < 32 && pos < len; i++, pos++) {
            out[pos] = (unsigned char)(in[pos] ^ block[i]);
        }
        counter++;
    }
}

static int encode_password(const char *password, char *out, size_t outsz)
{
    static const char hex[] = "0123456789abcdef";
    size_t plen = strlen(password);
    if (plen > MAX_PASS - 1) {
        return -1;
    }
    unsigned char nonce[8];
    unsigned char input[MAX_PASS];
    unsigned char output[MAX_PASS];
    make_nonce(nonce);
    memcpy(input, password, plen);
    gui_xor_stream(nonce, input, plen, output);
    size_t total = 8 + plen;
    if (outsz < total * 2 + 1) {
        secure_zero(input, sizeof(input));
        secure_zero(output, sizeof(output));
        return -1;
    }
    for (int i = 0; i < 8; i++) {
        out[i * 2] = hex[nonce[i] >> 4];
        out[i * 2 + 1] = hex[nonce[i] & 0x0f];
    }
    for (size_t i = 0; i < plen; i++) {
        out[(8 + i) * 2] = hex[output[i] >> 4];
        out[(8 + i) * 2 + 1] = hex[output[i] & 0x0f];
    }
    out[total * 2] = '\0';
    secure_zero(input, sizeof(input));
    secure_zero(output, sizeof(output));
    return 0;
}

static int decode_password(const char *hex_text, char *password, size_t outsz)
{
    size_t hexlen = strlen(hex_text);
    if (hexlen < 16 || (hexlen % 2) != 0) {
        return -1;
    }
    size_t total = hexlen / 2;
    if (total > 8 + MAX_PASS - 1) {
        return -1;
    }
    unsigned char raw[8 + MAX_PASS];
    for (size_t i = 0; i < total; i++) {
        int hi = hex_nibble((unsigned char)hex_text[i * 2]);
        int lo = hex_nibble((unsigned char)hex_text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        raw[i] = (unsigned char)((hi << 4) | lo);
    }
    size_t plen = total - 8;
    if (plen + 1 > outsz) {
        secure_zero(raw, sizeof(raw));
        return -1;
    }
    if (plen > 0) {
        gui_xor_stream(raw, raw + 8, plen, (unsigned char *)password);
    }
    password[plen] = '\0';
    int ok = (strlen(password) == plen);
    secure_zero(raw, sizeof(raw));
    if (!ok) {
        secure_zero(password, outsz);
        return -1;
    }
    return 0;
}

static int settings_path_for_config(const char *config_path, char *out,
                                    size_t outsz)
{
    const char *slash = strrchr(config_path, '/');
    if (slash == NULL) {
        return -1;
    }
    int n = snprintf(out, outsz, "%.*s/kamera-gui.json",
                     (int)(slash - config_path), config_path);
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

static int load_saved_settings(const char *path, SavedSettings *saved)
{
    memset(saved, 0, sizeof(*saved));
    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }
    char buf[8192];
    size_t got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (got == 0 || got >= sizeof(buf) - 1) {
        return -1;
    }
    buf[got] = '\0';

    char port_text[8];
    char enc[600];
    if (json_lookup_string(buf, got, "host", saved->host,
                           sizeof(saved->host)) != 0 ||
        json_lookup_string(buf, got, "port", port_text,
                           sizeof(port_text)) != 0 ||
        json_lookup_string(buf, got, "username", saved->username,
                           sizeof(saved->username)) != 0 ||
        json_lookup_string(buf, got, "password_enc", enc,
                           sizeof(enc)) != 0) {
        secure_zero(enc, sizeof(enc));
        fprintf(stderr, "UWAGA: nieprawidłowy plik ustawień GUI, ignoruję: %s\n",
                path);
        return -1;
    }

    int channels_ok = json_lookup_channels(buf, got, saved->channels);
    if (channels_ok < 0) {
        secure_zero(enc, sizeof(enc));
        fprintf(stderr, "UWAGA: nieprawidłowy plik ustawień GUI, ignoruję: %s\n",
                path);
        memset(saved, 0, sizeof(*saved));
        return -1;
    }
    saved->channels_present = (channels_ok == 1);

    char *end = NULL;
    long port = strtol(port_text, &end, 10);
    if (saved->host[0] == '\0' || saved->username[0] == '\0' ||
        end == port_text || *end != '\0' || port < 1 || port > 65535 ||
        decode_password(enc, saved->password, sizeof(saved->password)) != 0) {
        secure_zero(enc, sizeof(enc));
        fprintf(stderr, "UWAGA: nieprawidłowy plik ustawień GUI, ignoruję: %s\n",
                path);
        memset(saved, 0, sizeof(*saved));
        return -1;
    }
    secure_zero(enc, sizeof(enc));
    saved->port = (int)port;
    saved->present = 1;
    return 0;
}

static void write_json_escaped(FILE *f, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', f);
        }
        if (*p < 32) {
            fprintf(f, "\\u%04x", *p);
        } else {
            fputc(*p, f);
        }
    }
}

static int save_saved_settings(const char *path, const char *host, int port,
                               const char *username, const char *password,
                               const int channels[CAM_COUNT])
{
    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    int selected[CAM_COUNT];
    int selected_count = 0;
    for (int i = 0; i < CAM_COUNT; i++) {
        if (channels[i]) {
            selected[selected_count++] = i + 1;
        }
    }
    if (selected_count == 0) {
        fprintf(stderr, "UWAGA: nie zaznaczono żadnej kamery do zapisu.\n");
        return -1;
    }
    char enc[600];
    if (encode_password(password, enc, sizeof(enc)) != 0) {
        fprintf(stderr, "UWAGA: nie mogę ukryć hasła w pliku ustawień GUI.\n");
        return -1;
    }

    char tmp[1100];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        secure_zero(enc, sizeof(enc));
        return -1;
    }
    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        fprintf(stderr, "UWAGA: nie mogę zapisać ustawień GUI: %s (%s)\n",
                tmp, strerror(errno));
        secure_zero(enc, sizeof(enc));
        return -1;
    }
    chmod(tmp, 0600);
    fprintf(f, "{\n  \"version\": 3,\n  \"host\": \"");
    write_json_escaped(f, host);
    fprintf(f, "\",\n  \"port\": \"%d\",\n  \"username\": \"", port);
    write_json_escaped(f, username);
    fprintf(f, "\",\n  \"password_enc\": \"%s\",\n  \"channels\": [", enc);
    for (int i = 0; i < selected_count; i++) {
        fprintf(f, "%s%d", i > 0 ? ", " : "", selected[i]);
    }
    fprintf(f, "]\n}\n");
    secure_zero(enc, sizeof(enc));
    int failed = (ferror(f) != 0);
    if (fclose(f) != 0) {
        failed = 1;
    }
    if (failed) {
        unlink(tmp);
        return -1;
    }
    chmod(tmp, 0600);
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "UWAGA: nie mogę zapisać ustawień GUI: %s (%s)\n",
                path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void form_trim(char *text)
{
    char *start = text;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t')) {
        text[--len] = '\0';
    }
}

static void form_set_error(ConnectionForm *form, const char *text)
{
    snprintf(form->error, sizeof(form->error), "%s", text);
}

static void form_set_field(char *dst, size_t dstsz, const char *src)
{
    if (dstsz == 0) {
        return;
    }
    size_t len = strlen(src);
    if (len >= dstsz) {
        len = dstsz - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void form_set_channels_from_config(ConnectionForm *form,
                                          const Config *cfg)
{
    memset(form->channels, 0, sizeof(form->channels));
    for (int i = 0; i < cfg->channel_count; i++) {
        int ch = cfg->channels[i];
        if (ch >= 1 && ch <= CAM_COUNT) {
            form->channels[ch - 1] = 1;
        }
    }
    int any = 0;
    for (int i = 0; i < CAM_COUNT; i++) {
        if (form->channels[i]) {
            any = 1;
        }
    }
    if (!any) {
        for (int i = 0; i < CAM_COUNT; i++) {
            form->channels[i] = 1;
        }
    }
}

static void form_init(ConnectionForm *form, const Config *cfg,
                      const SavedSettings *saved)
{
    memset(form, 0, sizeof(*form));
    if (saved != NULL && saved->present) {
        form_set_field(form->host, sizeof(form->host), saved->host);
        snprintf(form->port, sizeof(form->port), "%d", saved->port);
        form_set_field(form->username, sizeof(form->username),
                       saved->username);
        form_set_field(form->password, sizeof(form->password),
                       saved->password);
        if (saved->channels_present) {
            memcpy(form->channels, saved->channels, sizeof(form->channels));
        } else {
            form_set_channels_from_config(form, cfg);
        }
        form->focus = FORM_PASS;
        form->password_replace = 1;
    } else {
        form_set_field(form->host, sizeof(form->host), cfg->host);
        snprintf(form->port, sizeof(form->port), "%d", cfg->port);
        form_set_field(form->username, sizeof(form->username), cfg->username);
        form_set_field(form->password, sizeof(form->password), cfg->password);
        form_set_channels_from_config(form, cfg);
        form->focus = FORM_HOST;
        form->password_replace = 1;
    }
}

static void form_append_text(ConnectionForm *form, const char *text)
{
    char *dst = NULL;
    size_t cap = 0;

    form->error[0] = '\0';
    if (form->focus == FORM_HOST) {
        dst = form->host;
        cap = sizeof(form->host);
    } else if (form->focus == FORM_PORT) {
        dst = form->port;
        cap = sizeof(form->port);
    } else if (form->focus == FORM_USER) {
        dst = form->username;
        cap = sizeof(form->username);
    } else if (form->focus == FORM_PASS) {
        dst = form->password;
        cap = sizeof(form->password);
        if (form->password_replace) {
            secure_zero(form->password, sizeof(form->password));
            form->password_replace = 0;
        }
    } else {
        return;
    }

    size_t len = strlen(dst);
    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; p++) {
        unsigned char c = *p;
        if (c < 32 || c > 126) {
            continue;
        }
        int allowed;
        if (form->focus == FORM_HOST) {
            allowed = isalnum(c) || c == '.' || c == '-' || c == '_';
        } else if (form->focus == FORM_PORT) {
            allowed = isdigit(c) != 0;
        } else if (form->focus == FORM_USER) {
            allowed = c != ' ' && c != '\t';
        } else {
            allowed = 1;
        }
        if (allowed && len + 1 < cap) {
            dst[len++] = (char)c;
            dst[len] = '\0';
        }
    }
}

static void form_backspace(ConnectionForm *form)
{
    form->error[0] = '\0';
    char *dst = NULL;
    if (form->focus == FORM_HOST) {
        dst = form->host;
    } else if (form->focus == FORM_PORT) {
        dst = form->port;
    } else if (form->focus == FORM_USER) {
        dst = form->username;
    } else if (form->focus == FORM_PASS) {
        dst = form->password;
    } else {
        return;
    }

    if (form->focus == FORM_PASS && form->password_replace) {
        secure_zero(form->password, sizeof(form->password));
        form->password_replace = 0;
        return;
    }
    size_t len = strlen(dst);
    if (len > 0) {
        dst[len - 1] = '\0';
    }
}

static void form_clear_field(ConnectionForm *form)
{
    form->error[0] = '\0';
    if (form->focus == FORM_HOST) {
        form->host[0] = '\0';
    } else if (form->focus == FORM_PORT) {
        form->port[0] = '\0';
    } else if (form->focus == FORM_USER) {
        form->username[0] = '\0';
    } else if (form->focus == FORM_PASS) {
        secure_zero(form->password, sizeof(form->password));
        form->password_replace = 0;
    }
}

static void form_cycle(ConnectionForm *form, int direction)
{
    form->focus = (form->focus + direction + FORM_COUNT) % FORM_COUNT;
}

static int form_port_value(const ConnectionForm *form)
{
    return (int)strtol(form->port, NULL, 10);
}

static int form_validate(ConnectionForm *form)
{
    form->error[0] = '\0';
    form_trim(form->host);
    form_trim(form->username);

    if (form->host[0] == '\0') {
        form_set_error(form, "PODAJ ADRES NVR");
        form->focus = FORM_HOST;
        return 0;
    }
    for (const char *p = form->host; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_')) {
            form_set_error(form, "ADRES MOZE ZAWIERAC TYLKO LITERY, CYFRY, . - _");
            form->focus = FORM_HOST;
            return 0;
        }
    }

    char *end = NULL;
    long port = strtol(form->port, &end, 10);
    if (end == form->port || *end != '\0' || port < 1 || port > 65535) {
        form_set_error(form, "NIEPRAWIDLOWY PORT (1-65535)");
        form->focus = FORM_PORT;
        return 0;
    }

    if (form->username[0] == '\0') {
        form_set_error(form, "PODAJ UZYTKOWNIKA");
        form->focus = FORM_USER;
        return 0;
    }
    return 1;
}

static void sleep_msec(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void set_camera_status(Camera *cam, int connected, const char *text)
{
    char previous[160];
    int new_state;
    previous[0] = '\0';

    if (connected) {
        new_state = 2;
    } else if (strncmp(text, "łączenie", strlen("łączenie")) == 0) {
        new_state = 1;
    } else {
        new_state = 3;
    }

    pthread_mutex_lock(&cam->lock);
    snprintf(previous, sizeof(previous), "%s", cam->status);
    cam->connected = connected;
    snprintf(cam->status, sizeof(cam->status), "%s", text);
    if (!connected) {
        cam->has_frame = 0;
    }
    pthread_mutex_unlock(&cam->lock);
    atomic_store(&cam->state, new_state);
    if (strcmp(previous, text) != 0) {
        fprintf(stderr, "[kamera %d] %s\n", cam->channel, text);
        fflush(stderr);
    }
}

static void url_encode(const char *src, char *dst, size_t dstsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    if (dstsz == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; p++) {
        int safe = isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~';
        if (safe) {
            if (used + 1 < dstsz) {
                dst[used] = (char)*p;
            }
            used++;
        } else {
            if (used + 3 < dstsz) {
                dst[used] = '%';
                dst[used + 1] = hex[*p >> 4];
                dst[used + 2] = hex[*p & 0x0F];
            }
            used += 3;
        }
    }
    dst[used < dstsz ? used : dstsz - 1] = '\0';
}

static int build_rtsp_url(const Camera *cam, char *out, size_t outsz)
{
    char user_enc[MAX_USER * 3 + 4];
    char pass_enc[MAX_PASS * 3 + 4];
    url_encode(cam->username, user_enc, sizeof(user_enc));
    url_encode(cam->password, pass_enc, sizeof(pass_enc));
    int n = snprintf(out, outsz, "rtsp://%s:%s@%s:%d/Streaming/Channels/%d%s",
                     user_enc, pass_enc, cam->host, cam->port,
                     cam->channel, cam->suffix);
    secure_zero(user_enc, sizeof(user_enc));
    secure_zero(pass_enc, sizeof(pass_enc));
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

static int camera_interrupt_cb(void *opaque)
{
    Camera *cam = (Camera *)opaque;
    return atomic_load(&cam->stop) ? 1 : 0;
}

static void camera_stream_once(Camera *cam)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *codec = NULL;
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    SwsContext *sws = NULL;
    uint8_t *rgb_tmp = NULL;
    size_t rgb_tmp_cap = 0;
    char url[2048];
    url[0] = '\0';
    AVDictionary *opts = NULL;

    fmt = avformat_alloc_context();
    if (fmt == NULL) {
        set_camera_status(cam, 0, "brak pamięci");
        goto done;
    }
    fmt->interrupt_callback.callback = camera_interrupt_cb;
    fmt->interrupt_callback.opaque = cam;

    if (build_rtsp_url(cam, url, sizeof(url)) != 0) {
        set_camera_status(cam, 0, "zbyt długi adres RTSP");
        goto done;
    }

    char timeout_us[32];
    snprintf(timeout_us, sizeof(timeout_us), "%d", cam->timeout_sec * 1000000);
    av_dict_set(&opts, "rtsp_transport", "tcp", 0);
    av_dict_set(&opts, "timeout", timeout_us, 0);
    av_dict_set(&opts, "stimeout", timeout_us, 0);
    av_dict_set(&opts, "connect_timeout", timeout_us, 0);

    set_camera_status(cam, 0, "łączenie...");
    int ret = avformat_open_input(&fmt, url, NULL, &opts);
    av_dict_free(&opts);
    opts = NULL;
    secure_zero(url, sizeof(url));
    url[0] = '\0';
    if (ret < 0) {
        char errmsg[96];
        char st[160];
        av_strerror(ret, errmsg, sizeof(errmsg));
        snprintf(st, sizeof(st), "błąd połączenia: %.90s", errmsg);
        set_camera_status(cam, 0, st);
        goto done;
    }

    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        set_camera_status(cam, 0, "brak informacji o strumieniu");
        goto done;
    }
    int vstream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vstream < 0) {
        set_camera_status(cam, 0, "brak strumienia wideo");
        goto done;
    }
    AVStream *st = fmt->streams[vstream];
    const AVCodec *decoder = avcodec_find_decoder(st->codecpar->codec_id);
    if (decoder == NULL) {
        set_camera_status(cam, 0, "nieznany kodek wideo");
        goto done;
    }
    codec = avcodec_alloc_context3(decoder);
    if (codec == NULL) {
        set_camera_status(cam, 0, "brak pamięci (dekoder)");
        goto done;
    }
    ret = avcodec_parameters_to_context(codec, st->codecpar);
    if (ret < 0) {
        set_camera_status(cam, 0, "błąd parametrów dekodera");
        goto done;
    }
    codec->thread_count = 1;
    codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ret = avcodec_open2(codec, decoder, NULL);
    if (ret < 0) {
        set_camera_status(cam, 0, "nie udało się otworzyć dekodera");
        goto done;
    }
    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (pkt == NULL || frame == NULL) {
        set_camera_status(cam, 0, "brak pamięci (klatki)");
        goto done;
    }

    set_camera_status(cam, 1, "połączono");
    int sw = 0;
    int sh = 0;
    enum AVPixelFormat sf = AV_PIX_FMT_NONE;

    while (!atomic_load(&cam->stop)) {
        ret = av_read_frame(fmt, pkt);
        if (ret < 0) {
            if (!atomic_load(&cam->stop)) {
                char errmsg[96];
                char stmsg[160];
                av_strerror(ret, errmsg, sizeof(errmsg));
                snprintf(stmsg, sizeof(stmsg), "brak sygnału: %.90s", errmsg);
                set_camera_status(cam, 0, stmsg);
            }
            break;
        }
        if (pkt->stream_index != vstream) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(codec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            continue;
        }
        for (;;) {
            ret = avcodec_receive_frame(codec, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) {
                break;
            }
            int fw = frame->width;
            int fh = frame->height;
            enum AVPixelFormat f = (enum AVPixelFormat)frame->format;
            if (fw > 0 && fh > 0) {
                if (sws == NULL || sw != fw || sh != fh || sf != f) {
                    if (sws != NULL) {
                        sws_freeContext(sws);
                        sws = NULL;
                    }
                    sws = sws_getContext(fw, fh, f, fw, fh, AV_PIX_FMT_RGB24,
                                         SWS_BILINEAR, NULL, NULL, NULL);
                    sw = fw;
                    sh = fh;
                    sf = f;
                }
                size_t need = (size_t)fw * (size_t)fh * 3;
                if (sws != NULL && need > rgb_tmp_cap) {
                    uint8_t *nb = realloc(rgb_tmp, need);
                    if (nb != NULL) {
                        rgb_tmp = nb;
                        rgb_tmp_cap = need;
                    }
                }
                if (sws != NULL && rgb_tmp != NULL && need <= rgb_tmp_cap) {
                    uint8_t *dst[4] = { rgb_tmp, NULL, NULL, NULL };
                    int linesize[4] = { fw * 3, 0, 0, 0 };
                    int scaled = sws_scale(sws,
                                           (const uint8_t *const *)frame->data,
                                           frame->linesize, 0, fh, dst, linesize);
                    if (scaled > 0) {
                        pthread_mutex_lock(&cam->lock);
                        if (need > cam->rgb_cap) {
                            uint8_t *nb = realloc(cam->rgb, need);
                            if (nb != NULL) {
                                cam->rgb = nb;
                                cam->rgb_cap = need;
                            }
                        }
                        if (cam->rgb != NULL && need <= cam->rgb_cap) {
                            memcpy(cam->rgb, rgb_tmp, need);
                            cam->width = fw;
                            cam->height = fh;
                            cam->has_frame = 1;
                            cam->seq++;
                        }
                        pthread_mutex_unlock(&cam->lock);
                    }
                }
            }
            av_frame_unref(frame);
        }
    }

done:
    if (url[0] != '\0') {
        secure_zero(url, sizeof(url));
    }
    if (opts != NULL) {
        av_dict_free(&opts);
    }
    if (sws != NULL) {
        sws_freeContext(sws);
    }
    free(rgb_tmp);
    if (pkt != NULL) {
        av_packet_free(&pkt);
    }
    if (frame != NULL) {
        av_frame_free(&frame);
    }
    if (codec != NULL) {
        avcodec_free_context(&codec);
    }
    if (fmt != NULL) {
        avformat_close_input(&fmt);
    }
}

static void *camera_thread(void *arg)
{
    Camera *cam = (Camera *)arg;
    while (!atomic_load(&cam->stop)) {
        camera_stream_once(cam);
        if (atomic_load(&cam->stop)) {
            break;
        }
        for (int i = 0; i < 20; i++) {
            if (atomic_load(&cam->stop)) {
                break;
            }
            sleep_msec(100);
        }
    }
    return NULL;
}

static int any_camera_started(const int started[])
{
    for (int i = 0; i < CAM_COUNT; i++) {
        if (started[i]) {
            return 1;
        }
    }
    return 0;
}

static void stop_camera_threads(Camera cameras[], int started[])
{
    for (int i = 0; i < CAM_COUNT; i++) {
        atomic_store(&cameras[i].stop, 1);
    }
    for (int i = 0; i < CAM_COUNT; i++) {
        if (started[i]) {
            pthread_join(cameras[i].thread, NULL);
            started[i] = 0;
        }
    }
}

static void start_configured_cameras(Camera cameras[], int started[])
{
    for (int i = 0; i < CAM_COUNT; i++) {
        if (started[i] || atomic_load(&cameras[i].state) != 1) {
            continue;
        }
        if (pthread_create(&cameras[i].thread, NULL, camera_thread,
                           &cameras[i]) == 0) {
            started[i] = 1;
        } else {
            set_camera_status(&cameras[i], 0, "błąd utworzenia wątku");
            fprintf(stderr, "[kamera %d] błąd utworzenia wątku\n",
                    cameras[i].channel);
        }
        sleep_msec(100);
    }
}

static void print_connection_info(const Camera *cam, int active_count,
                                  const char *stream)
{
    printf("kamera-gui: NVR %s:%d, kanały: %d, strumień: %s\n",
           cam->host, cam->port, active_count,
           strcmp(stream, "main") == 0 ? "główny (01)" : "podstrumień (02)");
    fflush(stdout);
}

static int configure_and_start_cameras(Camera cameras[], int started[],
                                       const ConnectionForm *form,
                                       int timeout_sec, const char *stream)
{
    int active = 0;
    int port = form_port_value(form);

    for (int i = 0; i < CAM_COUNT; i++) {
        Camera *cam = &cameras[i];
        secure_zero(cam->password, sizeof(cam->password));
        snprintf(cam->host, sizeof(cam->host), "%s", form->host);
        cam->port = port;
        snprintf(cam->username, sizeof(cam->username), "%s", form->username);
        snprintf(cam->suffix, sizeof(cam->suffix), "%s",
                 strcmp(stream, "main") == 0 ? "01" : "02");
        cam->timeout_sec = timeout_sec;
        pthread_mutex_lock(&cam->lock);
        cam->connected = 0;
        cam->has_frame = 0;
        cam->seq = 0;
        cam->width = 0;
        cam->height = 0;
        snprintf(cam->status, sizeof(cam->status), "brak w konfiguracji");
        pthread_mutex_unlock(&cam->lock);
        atomic_store(&cam->state, 0);
        atomic_store(&cam->stop, 0);
    }

    for (int i = 0; i < CAM_COUNT; i++) {
        if (!form->channels[i]) {
            continue;
        }
        int ch = i + 1;
        Camera *cam = &cameras[ch - 1];
        if (atomic_load(&cam->state) == 1) {
            continue;
        }
        secure_zero(cam->password, sizeof(cam->password));
        snprintf(cam->password, sizeof(cam->password), "%s", form->password);
        pthread_mutex_lock(&cam->lock);
        cam->connected = 0;
        cam->has_frame = 0;
        snprintf(cam->status, sizeof(cam->status), "łączenie...");
        pthread_mutex_unlock(&cam->lock);
        atomic_store(&cam->state, 1);
        active++;
    }

    start_configured_cameras(cameras, started);
    return active;
}

/* Uruchamia brakujące kamery (wszystkie 1..8) na potrzeby podglądu w
   trybie wyboru kamer. Nie przerywa kamer już działających. */
static int prepare_all_cameras_preview(Camera cameras[], int started[],
                                       const ConnectionForm *form,
                                       int timeout_sec, const char *stream)
{
    int started_now = 0;
    int port = form_port_value(form);
    for (int i = 0; i < CAM_COUNT; i++) {
        if (started[i] || atomic_load(&cameras[i].state) != 0) {
            continue;
        }
        Camera *cam = &cameras[i];
        secure_zero(cam->password, sizeof(cam->password));
        snprintf(cam->host, sizeof(cam->host), "%s", form->host);
        cam->port = port;
        snprintf(cam->username, sizeof(cam->username), "%s", form->username);
        snprintf(cam->password, sizeof(cam->password), "%s", form->password);
        snprintf(cam->suffix, sizeof(cam->suffix), "%s",
                 strcmp(stream, "main") == 0 ? "01" : "02");
        cam->timeout_sec = timeout_sec;
        pthread_mutex_lock(&cam->lock);
        cam->connected = 0;
        cam->has_frame = 0;
        cam->seq = 0;
        cam->width = 0;
        cam->height = 0;
        snprintf(cam->status, sizeof(cam->status), "łączenie...");
        pthread_mutex_unlock(&cam->lock);
        atomic_store(&cam->state, 1);
        atomic_store(&cam->stop, 0);
        started_now++;
    }
    if (started_now > 0) {
        start_configured_cameras(cameras, started);
    }
    return started_now;
}

/* Zatrzymuje kamery, które nie są zaznaczone w channels (np. podgląd
   uruchomiony tylko na czas wyboru albo kamerę wyłączoną przez użytkownika). */
static void stop_cameras_not_selected(Camera cameras[], int started[],
                                      const int channels[CAM_COUNT])
{
    for (int i = 0; i < CAM_COUNT; i++) {
        if (!channels[i] && started[i]) {
            atomic_store(&cameras[i].stop, 1);
        }
    }
    for (int i = 0; i < CAM_COUNT; i++) {
        if (!started[i] || channels[i]) {
            continue;
        }
        pthread_join(cameras[i].thread, NULL);
        started[i] = 0;
        Camera *cam = &cameras[i];
        secure_zero(cam->password, sizeof(cam->password));
        pthread_mutex_lock(&cam->lock);
        cam->connected = 0;
        cam->has_frame = 0;
        cam->seq = 0;
        cam->width = 0;
        cam->height = 0;
        snprintf(cam->status, sizeof(cam->status), "wyłączona");
        pthread_mutex_unlock(&cam->lock);
        atomic_store(&cam->state, 0);
        atomic_store(&cam->stop, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Układy i rysowanie SDL                                              */
/* ------------------------------------------------------------------ */

/* Automatyczny układ okien: liczba okien = liczba wybranych kamer.
   Każdy wiersz wypełnia całą szerokość okna, wiersze mają równą wysokość. */
static int auto_row_sizes(int count, int rows[CAM_COUNT])
{
    switch (count) {
    case 1:
        rows[0] = 1;
        return 1;
    case 2:
        rows[0] = 2;
        return 1;
    case 3:
        rows[0] = 1;
        rows[1] = 2;
        return 2;
    case 4:
        rows[0] = 2;
        rows[1] = 2;
        return 2;
    case 5:
        rows[0] = 2;
        rows[1] = 3;
        return 2;
    case 6:
        rows[0] = 3;
        rows[1] = 3;
        return 2;
    case 7:
        rows[0] = 3;
        rows[1] = 4;
        return 2;
    case 8:
        rows[0] = 4;
        rows[1] = 4;
        return 2;
    default:
        if (count < 1) {
            return 0;
        }
        if (count > CAM_COUNT) {
            count = CAM_COUNT;
        }
        rows[0] = count;
        return 1;
    }
}

static int compute_grid_tiles(int count, const SDL_Rect *area,
                              SDL_Rect tiles[CAM_COUNT])
{
    if (count < 1 || area->w < 1 || area->h < 1) {
        return 0;
    }
    if (count > CAM_COUNT) {
        count = CAM_COUNT;
    }
    int rows[CAM_COUNT];
    int row_count = auto_row_sizes(count, rows);
    int idx = 0;
    for (int r = 0; r < row_count; r++) {
        int cols = rows[r];
        if (cols < 1) {
            cols = 1;
        }
        int y0 = area->y + (r * area->h) / row_count;
        int y1 = area->y + ((r + 1) * area->h) / row_count;
        for (int c = 0; c < cols && idx < count; c++) {
            int x0 = area->x + (c * area->w) / cols;
            int x1 = area->x + ((c + 1) * area->w) / cols;
            SDL_Rect rect = { x0, y0, x1 - x0, y1 - y0 };
            if (rect.w < 1) {
                rect.w = 1;
            }
            if (rect.h < 1) {
                rect.h = 1;
            }
            tiles[idx++] = rect;
        }
    }
    return idx;
}

static int tile_at_position(const SDL_Rect tiles[CAM_COUNT], int count,
                            int mx, int my)
{
    for (int i = 0; i < count && i < CAM_COUNT; i++) {
        const SDL_Rect *r = &tiles[i];
        if (mx >= r->x && mx < r->x + r->w && my >= r->y && my < r->y + r->h) {
            return i + 1;
        }
    }
    return 0;
}

/* Kolejność kamer w oknach: wpisy 0..n-1 to numery kamer (1..8) pokazywane
   w kolejnych kafelkach. Przeciągnięcie kafelka zamienia wpisy miejscami. */
static int build_slot_channels(const int channels[CAM_COUNT],
                               int slots[CAM_COUNT])
{
    int n = 0;
    for (int i = 0; i < CAM_COUNT; i++) {
        if (channels[i]) {
            slots[n++] = i + 1;
        }
    }
    return n;
}

static const char font_chars[] =
    " ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789/-.:?+%=,()";

static const unsigned char font_rows[][7] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /*   */
    { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* A */
    { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E }, /* B */
    { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, /* C */
    { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E }, /* D */
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, /* E */
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 }, /* F */
    { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, /* G */
    { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* H */
    { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* I */
    { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C }, /* J */
    { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, /* K */
    { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, /* L */
    { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, /* M */
    { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* N */
    { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* O */
    { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 }, /* P */
    { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, /* Q */
    { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 }, /* R */
    { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, /* S */
    { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 }, /* T */
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* U */
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 }, /* V */
    { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 }, /* W */
    { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 }, /* X */
    { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 }, /* Y */
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F }, /* Z */
    { 0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F }, /* a */
    { 0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E }, /* b */
    { 0x00, 0x00, 0x0E, 0x11, 0x10, 0x11, 0x0E }, /* c */
    { 0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F }, /* d */
    { 0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E }, /* e */
    { 0x0C, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08 }, /* f */
    { 0x00, 0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01 }, /* g */
    { 0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11 }, /* h */
    { 0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E }, /* i */
    { 0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C }, /* j */
    { 0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12 }, /* k */
    { 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x06 }, /* l */
    { 0x00, 0x00, 0x1B, 0x15, 0x15, 0x15, 0x15 }, /* m */
    { 0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11 }, /* n */
    { 0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E }, /* o */
    { 0x00, 0x00, 0x1E, 0x11, 0x11, 0x1E, 0x10 }, /* p */
    { 0x00, 0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01 }, /* q */
    { 0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10 }, /* r */
    { 0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E }, /* s */
    { 0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06 }, /* t */
    { 0x00, 0x00, 0x11, 0x11, 0x11, 0x11, 0x0F }, /* u */
    { 0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04 }, /* v */
    { 0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A }, /* w */
    { 0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11 }, /* x */
    { 0x00, 0x00, 0x11, 0x11, 0x11, 0x0F, 0x01 }, /* y */
    { 0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F }, /* z */
    { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, /* 0 */
    { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 1 */
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, /* 2 */
    { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E }, /* 3 */
    { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, /* 4 */
    { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, /* 5 */
    { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, /* 6 */
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, /* 7 */
    { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, /* 8 */
    { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C }, /* 9 */
    { 0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10 }, /* / */
    { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 }, /* - */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C }, /* . */
    { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 }, /* : */
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 }, /* ? */
    { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 }, /* + */
    { 0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13 }, /* % */
    { 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00, 0x00 }, /* = */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x18 }, /* , */
    { 0x04, 0x08, 0x10, 0x10, 0x10, 0x08, 0x04 }, /* ( */
    { 0x04, 0x02, 0x01, 0x01, 0x01, 0x02, 0x04 }  /* ) */
};

_Static_assert(sizeof(font_rows) / sizeof(font_rows[0]) ==
                   sizeof(font_chars) - 1,
               "font table mismatch");

static int font_index(char c)
{
    const char *p = strchr(font_chars, c);
    if (p == NULL) {
        p = strchr(font_chars, '?');
    }
    return (int)(p - font_chars);
}

static int text_width(const char *text, int scale)
{
    int len = (int)strlen(text);
    if (len <= 0) {
        return 0;
    }
    return len * 5 * scale + (len - 1) * scale;
}

static void text_pass(SDL_Renderer *renderer, int x, int y, int scale,
                      const char *text, Uint8 cr, Uint8 cg, Uint8 cb)
{
    int cursor = x;
    SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
    for (const char *p = text; *p != '\0'; p++) {
        int gi = font_index(*p);
        for (int row = 0; row < 7; row++) {
            unsigned bits = font_rows[gi][row];
            for (int col = 0; col < 5; col++) {
                if ((bits >> (4 - col)) & 1u) {
                    SDL_Rect px = { cursor + col * scale, y + row * scale, scale, scale };
                    SDL_RenderFillRect(renderer, &px);
                }
            }
        }
        cursor += 6 * scale;
    }
}

static void draw_text(SDL_Renderer *renderer, int x, int y, int scale,
                      const char *text, Uint8 cr, Uint8 cg, Uint8 cb)
{
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 200);
    int dx = scale > 1 ? scale / 2 : 1;
    text_pass(renderer, x + dx, y + dx, scale, text, 0, 0, 0);
    text_pass(renderer, x, y, scale, text, cr, cg, cb);
}

static void draw_chip(SDL_Renderer *renderer, int x, int y, int scale,
                      const char *text, Uint8 cr, Uint8 cg, Uint8 cb)
{
    int tw = text_width(text, scale);
    int th = 7 * scale;
    int pad = 3 * scale;
    SDL_Rect bg = { x, y, tw + 2 * pad, th + 2 * pad };
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
    SDL_RenderFillRect(renderer, &bg);
    draw_text(renderer, x + pad, y + pad, scale, text, cr, cg, cb);
}

static void draw_channel_badge(SDL_Renderer *renderer, int channel, int x, int y,
                               int scale)
{
    char text[8];
    snprintf(text, sizeof(text), "%d", channel);
    draw_chip(renderer, x, y, scale, text, 255, 230, 120);
}

static void draw_outline(SDL_Renderer *renderer, const SDL_Rect *r, int t,
                         Uint8 cr, Uint8 cg, Uint8 cb)
{
    SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
    SDL_Rect top = { r->x, r->y, r->w, t };
    SDL_Rect bottom = { r->x, r->y + r->h - t, r->w, t };
    SDL_Rect left = { r->x, r->y, t, r->h };
    SDL_Rect right = { r->x + r->w - t, r->y, t, r->h };
    SDL_RenderFillRect(renderer, &top);
    SDL_RenderFillRect(renderer, &bottom);
    SDL_RenderFillRect(renderer, &left);
    SDL_RenderFillRect(renderer, &right);
}

typedef struct {
    SDL_Texture *tex[CAM_COUNT];
    int tex_w[CAM_COUNT];
    int tex_h[CAM_COUNT];
    unsigned long long last_seq[CAM_COUNT];
} RenderCache;

static void draw_camera_tile(SDL_Renderer *renderer, RenderCache *cache,
                             Camera *cam, const SDL_Rect *tile, int badge)
{
    int idx = cam->channel - 1;
    if (idx < 0 || idx >= CAM_COUNT) {
        return;
    }
    SDL_Rect inner = { tile->x + 1, tile->y + 1, tile->w - 2, tile->h - 2 };
    if (inner.w < 1) {
        inner.w = 1;
    }
    if (inner.h < 1) {
        inner.h = 1;
    }

    SDL_SetRenderDrawColor(renderer, 10, 14, 20, 255);
    SDL_RenderFillRect(renderer, &inner);

    int has_frame = 0;
    unsigned long long seq = 0;
    int width = 0;
    int height = 0;
    int state = atomic_load(&cam->state);
    pthread_mutex_lock(&cam->lock);
    has_frame = cam->has_frame;
    seq = cam->seq;
    width = cam->width;
    height = cam->height;
    if (has_frame && cam->rgb != NULL && width > 0 && height > 0) {
        if (cache->tex[idx] == NULL || cache->tex_w[idx] != width ||
            cache->tex_h[idx] != height) {
            if (cache->tex[idx] != NULL) {
                SDL_DestroyTexture(cache->tex[idx]);
                cache->tex[idx] = NULL;
            }
            cache->tex[idx] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24,
                                                SDL_TEXTUREACCESS_STREAMING,
                                                width, height);
            if (cache->tex[idx] != NULL) {
                SDL_SetTextureScaleMode(cache->tex[idx], SDL_ScaleModeLinear);
                cache->tex_w[idx] = width;
                cache->tex_h[idx] = height;
                cache->last_seq[idx] = 0;
            }
        }
        if (cache->tex[idx] != NULL && cache->last_seq[idx] != seq) {
            if (SDL_UpdateTexture(cache->tex[idx], NULL, cam->rgb, width * 3) == 0) {
                cache->last_seq[idx] = seq;
            }
        }
    }
    pthread_mutex_unlock(&cam->lock);

    if (has_frame && cache->tex[idx] != NULL) {
        SDL_Rect dst = inner;
        if (width > 0 && height > 0) {
            double src_aspect = (double)width / (double)height;
            double dst_aspect = (double)inner.w / (double)inner.h;
            if (src_aspect > dst_aspect) {
                int dh = (int)((double)inner.w / src_aspect + 0.5);
                if (dh < 1) {
                    dh = 1;
                }
                dst.y = inner.y + (inner.h - dh) / 2;
                dst.h = dh;
            } else {
                int dw = (int)((double)inner.h * src_aspect + 0.5);
                if (dw < 1) {
                    dw = 1;
                }
                dst.x = inner.x + (inner.w - dw) / 2;
                dst.w = dw;
            }
        }
        SDL_RenderCopy(renderer, cache->tex[idx], NULL, &dst);
    } else {
        SDL_Rect mark = {
            inner.x + inner.w / 2 - 18, inner.y + inner.h / 2 - 3, 36, 6
        };
        SDL_SetRenderDrawColor(renderer, 45, 55, 70, 255);
        SDL_RenderFillRect(renderer, &mark);
        SDL_Rect m2 = { inner.x + inner.w / 2 - 3, inner.y + inner.h / 2 - 18, 6, 36 };
        SDL_RenderFillRect(renderer, &m2);

        const char *label;
        Uint8 lr, lg, lb;
        if (state == 0) {
            label = "WYLACZONA";
            lr = 150; lg = 150; lb = 150;
        } else if (state == 3) {
            label = "BLAD";
            lr = 255; lg = 90; lb = 90;
        } else {
            label = "CZEKAM";
            lr = 255; lg = 210; lb = 80;
        }
        int scale = (inner.w > 420 && inner.h > 260) ? 3 : 2;
        while (scale > 1 && text_width(label, scale) > inner.w - 12) {
            scale--;
        }
        int tw = text_width(label, scale);
        int th = 7 * scale;
        int tx = inner.x + (inner.w - tw) / 2;
        int ty = inner.y + (inner.h - th) / 2 + 26;
        if (tx < inner.x + 4) {
            tx = inner.x + 4;
        }
        if (ty + th > inner.y + inner.h - 4) {
            ty = inner.y + inner.h - th - 4;
        }
        draw_text(renderer, tx, ty, scale, label, lr, lg, lb);
    }

    if (state == 2) {
        draw_outline(renderer, tile, 2, 60, 200, 120);
    } else if (state == 1) {
        draw_outline(renderer, tile, 2, 230, 190, 60);
    } else if (state == 3) {
        draw_outline(renderer, tile, 2, 220, 60, 60);
    } else {
        draw_outline(renderer, tile, 2, 80, 85, 95);
    }
    if (badge) {
        int badge_scale = tile->w >= 500 ? 4 : 3;
        draw_channel_badge(renderer, cam->channel, tile->x + 8, tile->y + 8,
                           badge_scale);
    }
}

typedef struct {
    int active;     /* lewy przycisk wciśnięty na kafelku */
    int dragging;   /* ruch przekroczył próg — trwa przeciąganie */
    int slot;       /* slot źródłowy (1..8) */
    int start_x;
    int start_y;
    int x;
    int y;
    int hover;      /* slot pod kursorem (1..8) albo 0 */
} DragState;

static void drag_reset(DragState *drag)
{
    memset(drag, 0, sizeof(*drag));
}

static void draw_swap_overlay(SDL_Renderer *renderer,
                              const SDL_Rect tiles[CAM_COUNT], int count,
                              const DragState *drag)
{
    if (!drag->active) {
        return;
    }
    if (drag->slot >= 1 && drag->slot <= count) {
        draw_outline(renderer, &tiles[drag->slot - 1], 3, 255, 205, 70);
    }
    if (drag->dragging && drag->hover >= 1 && drag->hover <= count &&
        drag->hover != drag->slot) {
        draw_outline(renderer, &tiles[drag->hover - 1], 4, 90, 255, 150);
    }
}

typedef struct {
    SDL_Rect panel;
    SDL_Rect fields[4];
    SDL_Rect connect_btn;
    SDL_Rect cancel_btn;
    SDL_Rect eye_btn;
    int scale;
    int label_x;
    int field_x;
    int row_h;
} DialogLayout;

static void dialog_layout(int win_w, int win_h, DialogLayout *out)
{
    memset(out, 0, sizeof(*out));
    int scale = (win_w >= 900 && win_h >= 600) ? 3 : 2;

    int panel_w = win_w - 40;
    if (panel_w > 920) {
        panel_w = 920;
    }
    if (panel_w > win_w - 20) {
        panel_w = win_w - 20;
    }
    if (panel_w < 360) {
        panel_w = win_w - 20;
    }

    int panel_h = win_h - 40;
    int max_h = scale == 3 ? 540 : 430;
    if (panel_h > max_h) {
        panel_h = max_h;
    }
    if (panel_h < 300) {
        panel_h = win_h - 20;
    }

    int px = (win_w - panel_w) / 2;
    int py = (win_h - panel_h) / 2;
    out->panel.x = px;
    out->panel.y = py;
    out->panel.w = panel_w;
    out->panel.h = panel_h;
    out->scale = scale;

    int margin = 26;
    int label_w = text_width("UZYTKOWNIK", scale) + 16;
    out->label_x = px + margin;
    out->field_x = out->label_x + label_w + 18;
    int field_w = px + panel_w - margin - out->field_x;
    if (field_w < 160) {
        field_w = 160;
    }

    out->row_h = scale == 3 ? 62 : 48;
    int row_start = py + (scale == 3 ? 116 : 94);
    int field_h = 7 * scale + 14;
    for (int i = 0; i < 4; i++) {
        out->fields[i].x = out->field_x;
        out->fields[i].y = row_start + i * out->row_h;
        out->fields[i].w = field_w;
        out->fields[i].h = field_h;
    }

    int eye_w = text_width("POKAZ", scale) + 16;
    if (eye_w < 64) {
        eye_w = 64;
    }
    out->eye_btn.x = out->fields[FORM_PASS].x + field_w - eye_w - 4;
    out->eye_btn.y = out->fields[FORM_PASS].y + 4;
    out->eye_btn.w = eye_w;
    out->eye_btn.h = field_h - 8;

    int btn_h = 7 * scale + 20;
    int btn_w = 210;
    if (btn_w > panel_w / 3) {
        btn_w = panel_w / 3;
    }
    if (btn_w < 120) {
        btn_w = 120;
    }
    int gap = 24;
    int total = btn_w * 2 + gap;
    int btn_x = px + (panel_w - total) / 2;
    int btn_y = py + panel_h - btn_h - (scale == 3 ? 74 : 56);
    out->connect_btn.x = btn_x;
    out->connect_btn.y = btn_y;
    out->connect_btn.w = btn_w;
    out->connect_btn.h = btn_h;
    out->cancel_btn.x = btn_x + btn_w + gap;
    out->cancel_btn.y = btn_y;
    out->cancel_btn.w = btn_w;
    out->cancel_btn.h = btn_h;
}

static int point_in_rect(int x, int y, const SDL_Rect *r)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static void draw_dialog(SDL_Renderer *renderer, int win_w, int win_h,
                        const ConnectionForm *form)
{
    DialogLayout lay;
    dialog_layout(win_w, win_h, &lay);
    int s = lay.scale;

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 205);
    SDL_Rect full = { 0, 0, win_w, win_h };
    SDL_RenderFillRect(renderer, &full);

    SDL_SetRenderDrawColor(renderer, 18, 22, 30, 255);
    SDL_RenderFillRect(renderer, &lay.panel);
    draw_outline(renderer, &lay.panel, 2, 80, 95, 120);

    int title_scale = s + 1;
    draw_text(renderer, lay.panel.x + 26, lay.panel.y + 16, title_scale,
              "POLACZENIE Z NVR", 245, 248, 255);
    draw_text(renderer, lay.panel.x + 28,
              lay.panel.y + 16 + 7 * title_scale + 10, 2,
              "ADRES, UZYTKOWNIK I HASLO", 150, 165, 190);

    static const char *labels[4] = { "ADRES NVR", "PORT", "UZYTKOWNIK", "HASLO" };
    char port_text[8];
    snprintf(port_text, sizeof(port_text), "%s", form->port);
    const char *values[4] = { form->host, port_text, form->username,
                              form->password };

    int pad = 8;
    for (int i = 0; i < 4; i++) {
        SDL_Rect f = lay.fields[i];
        int ty = f.y + (f.h - 7 * s) / 2;
        draw_text(renderer, lay.label_x, ty, s, labels[i], 205, 214, 230);

        SDL_SetRenderDrawColor(renderer, 8, 12, 18, 255);
        SDL_RenderFillRect(renderer, &f);
        int focused = form->focus == i;
        draw_outline(renderer, &f, 2,
                     focused ? 255 : 70,
                     focused ? 210 : 80,
                     focused ? 80 : 100);

        const char *value = values[i];
        int len = (int)strlen(value);
        int text_limit = f.w - 2 * pad;
        if (i == FORM_PASS) {
            text_limit -= lay.eye_btn.w + 8;
        }
        int max_chars = text_limit / (6 * s);
        if (max_chars < 1) {
            max_chars = 1;
        }
        char masked[MAX_PASS];
        const char *show = value;
        int shown = len;
        if (i == FORM_PASS && !form->show_password) {
            int n = len < max_chars ? len : max_chars;
            for (int k = 0; k < n; k++) {
                masked[k] = '*';
            }
            masked[n] = '\0';
            show = masked;
            shown = n;
        } else if (len > max_chars) {
            show = value + (len - max_chars);
            shown = max_chars;
        }

        draw_text(renderer, f.x + pad, ty, s, show, 245, 248, 255);
        if (focused && (SDL_GetTicks() % 1000) < 600) {
            SDL_Rect caret = { f.x + pad + shown * 6 * s, ty, s, 7 * s };
            SDL_SetRenderDrawColor(renderer, 255, 220, 90, 255);
            SDL_RenderFillRect(renderer, &caret);
        }
    }

    {
        SDL_Rect b = lay.eye_btn;
        int es = 2;
        SDL_SetRenderDrawColor(renderer,
                               form->show_password ? 55 : 30,
                               form->show_password ? 75 : 40,
                               form->show_password ? 105 : 55, 255);
        SDL_RenderFillRect(renderer, &b);
        draw_outline(renderer, &b, 2,
                     form->show_password ? 255 : 80,
                     form->show_password ? 210 : 95,
                     form->show_password ? 80 : 120);
        const char *label = form->show_password ? "UKRYJ" : "POKAZ";
        int tw = text_width(label, es);
        int th = 7 * es;
        draw_text(renderer, b.x + (b.w - tw) / 2, b.y + (b.h - th) / 2, es,
                  label, 235, 238, 245);
    }

    if (form->error[0] != '\0') {
        int es = 2;
        while (es > 1 && text_width(form->error, es) > lay.panel.w - 52) {
            es--;
        }
        draw_text(renderer, lay.panel.x + 26, lay.connect_btn.y - 30, es,
                  form->error, 255, 95, 95);
    }

    const char *btn_labels[2] = { "POLACZ", "ANULUJ" };
    const SDL_Rect *btns[2] = { &lay.connect_btn, &lay.cancel_btn };
    for (int i = 0; i < 2; i++) {
        const SDL_Rect *b = btns[i];
        int focused = form->focus == FORM_CONNECT + i;
        SDL_SetRenderDrawColor(renderer,
                               focused ? 55 : 30,
                               focused ? 75 : 40,
                               focused ? 105 : 55, 255);
        SDL_RenderFillRect(renderer, b);
        draw_outline(renderer, b, 2,
                     focused ? 255 : 80,
                     focused ? 210 : 95,
                     focused ? 80 : 120);
        int tw = text_width(btn_labels[i], s);
        int th = 7 * s;
        int tx = b->x + (b->w - tw) / 2;
        int ty = b->y + (b->h - th) / 2;
        draw_text(renderer, tx, ty, s, btn_labels[i], 245, 248, 255);
    }

    const char *hint1 = "TAB = NASTEPNE POLE   CTRL+U = WYCZYSC   F2 = POKAZ HASLO";
    const char *hint2 = "ENTER = POLACZ   ESC = ANULUJ";
    int hs = 2;
    if (text_width(hint1, hs) > lay.panel.w - 40 ||
        text_width(hint2, hs) > lay.panel.w - 40) {
        hs = 1;
    }
    int hy2 = lay.panel.y + lay.panel.h - 7 * hs - 12;
    int hy1 = hy2 - 7 * hs - 8;
    int hw1 = text_width(hint1, hs);
    int hw2 = text_width(hint2, hs);
    draw_text(renderer, lay.panel.x + (lay.panel.w - hw1) / 2, hy1, hs,
              hint1, 150, 165, 190);
    draw_text(renderer, lay.panel.x + (lay.panel.w - hw2) / 2, hy2, hs,
              hint2, 150, 165, 190);
}

enum {
    DIALOG_NONE = 0,
    DIALOG_APPLY,
    DIALOG_CANCEL
};

static int dialog_handle_event(const SDL_Event *ev, ConnectionForm *form,
                               int win_w, int win_h)
{
    if (ev->type == SDL_TEXTINPUT) {
        form_append_text(form, ev->text.text);
        return DIALOG_NONE;
    }

    if (ev->type == SDL_KEYDOWN) {
        SDL_Keycode key = ev->key.keysym.sym;
        SDL_Keymod mod = (SDL_Keymod)ev->key.keysym.mod;
        if (ev->key.repeat && key != SDLK_BACKSPACE) {
            return DIALOG_NONE;
        }
        if (key == SDLK_TAB) {
            form_cycle(form, (mod & KMOD_SHIFT) ? -1 : 1);
        } else if (key == SDLK_UP) {
            form_cycle(form, -1);
        } else if (key == SDLK_DOWN) {
            form_cycle(form, 1);
        } else if (key == SDLK_BACKSPACE) {
            form_backspace(form);
        } else if (key == SDLK_u && (mod & KMOD_CTRL)) {
            form_clear_field(form);
        } else if (key == SDLK_F2) {
            form->show_password = !form->show_password;
            form->focus = FORM_PASS;
        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (form->focus == FORM_CANCEL) {
                return DIALOG_CANCEL;
            }
            return DIALOG_APPLY;
        } else if (key == SDLK_ESCAPE) {
            return DIALOG_CANCEL;
        }
        return DIALOG_NONE;
    }

    if (ev->type == SDL_MOUSEBUTTONDOWN && ev->button.button == SDL_BUTTON_LEFT) {
        DialogLayout lay;
        dialog_layout(win_w, win_h, &lay);
        int x = ev->button.x;
        int y = ev->button.y;
        if (point_in_rect(x, y, &lay.eye_btn)) {
            form->show_password = !form->show_password;
            form->focus = FORM_PASS;
            return DIALOG_NONE;
        }
        for (int i = 0; i < 4; i++) {
            if (point_in_rect(x, y, &lay.fields[i])) {
                form->focus = i;
                return DIALOG_NONE;
            }
        }
        if (point_in_rect(x, y, &lay.connect_btn)) {
            form->focus = FORM_CONNECT;
            return DIALOG_APPLY;
        }
        if (point_in_rect(x, y, &lay.cancel_btn)) {
            form->focus = FORM_CANCEL;
            return DIALOG_CANCEL;
        }
    }
    return DIALOG_NONE;
}

/* ------------------------------------------------------------------ */
/* Wybór kamer widocznych w podglądzie (po połączeniu, zębatka / K)     */
/* ------------------------------------------------------------------ */

typedef struct {
    SDL_Rect area;          /* obszar siatki 4x2 z podgladami kamer */
    SDL_Rect tiles[CAM_COUNT];
    SDL_Rect apply_btn;
    SDL_Rect cancel_btn;
    int header_h;
    int footer_h;
    int scale;
} PickerLayout;

static void picker_layout(int win_w, int win_h, PickerLayout *out)
{
    memset(out, 0, sizeof(*out));
    int scale = (win_w >= 900 && win_h >= 600) ? 3 : 2;
    out->scale = scale;
    int header_h = scale == 3 ? 74 : 58;
    int footer_h = scale == 3 ? 64 : 54;
    out->header_h = header_h;
    out->footer_h = footer_h;

    int avail_w = win_w > 0 ? win_w : 1;
    int avail_h = win_h - header_h - footer_h;
    if (avail_h < 40) {
        avail_h = 40;
    }
    double ratio = (16.0 * 4) / (9.0 * 2); /* 4x2 - wszystkie 8 kamer */
    double ar = (double)avail_w / (double)avail_h;
    int w, h;
    if (ar > ratio) {
        h = avail_h;
        w = (int)(h * ratio + 0.5);
    } else {
        w = avail_w;
        h = (int)(w / ratio + 0.5);
    }
    if (w < 8) {
        w = 8;
    }
    if (h < 8) {
        h = 8;
    }
    out->area.x = (win_w - w) / 2;
    out->area.y = header_h + (avail_h - h) / 2;
    out->area.w = w;
    out->area.h = h;
    compute_grid_tiles(CAM_COUNT, &out->area, out->tiles);

    int btn_h = 7 * scale + 20;
    int btn_w = 240;
    int max_btn = (win_w - 48 - 24) / 2;
    if (max_btn < 120) {
        max_btn = 120;
    }
    if (btn_w > max_btn) {
        btn_w = max_btn;
    }
    int btn_gap = 24;
    int total = btn_w * 2 + btn_gap;
    int btn_x = (win_w - total) / 2;
    int btn_y = win_h - footer_h + (footer_h - btn_h) / 2;
    out->apply_btn.x = btn_x;
    out->apply_btn.y = btn_y;
    out->apply_btn.w = btn_w;
    out->apply_btn.h = btn_h;
    out->cancel_btn.x = btn_x + btn_w + btn_gap;
    out->cancel_btn.y = btn_y;
    out->cancel_btn.w = btn_w;
    out->cancel_btn.h = btn_h;
}

static SDL_Rect settings_button(int win_w)
{
    SDL_Rect r = { win_w - 12 - 44, 10, 44, 44 };
    return r;
}

static void fill_circle(SDL_Renderer *renderer, int cx, int cy, int radius,
                        Uint8 cr, Uint8 cg, Uint8 cb, Uint8 ca)
{
    SDL_SetRenderDrawColor(renderer, cr, cg, cb, ca);
    for (int dy = -radius; dy <= radius; dy++) {
        int maxdx = 0;
        for (int dx = 0; dx <= radius; dx++) {
            if (dx * dx + dy * dy <= radius * radius) {
                maxdx = dx;
            }
        }
        SDL_Rect line = { cx - maxdx, cy + dy, maxdx * 2 + 1, 1 };
        SDL_RenderFillRect(renderer, &line);
    }
}

static void draw_gear_button(SDL_Renderer *renderer, const SDL_Rect *r)
{
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 10, 14, 22, 200);
    SDL_RenderFillRect(renderer, r);
    draw_outline(renderer, r, 2, 105, 120, 145);

    int cx = r->x + r->w / 2;
    int cy = r->y + r->h / 2;
    const int tx[8] = { 0, 11, 15, 11, 0, -11, -15, -11 };
    const int ty[8] = { -15, -11, 0, 11, 15, 11, 0, -11 };
    SDL_SetRenderDrawColor(renderer, 225, 232, 245, 255);
    for (int i = 0; i < 8; i++) {
        SDL_Rect tooth = { cx + tx[i] - 3, cy + ty[i] - 3, 7, 7 };
        SDL_RenderFillRect(renderer, &tooth);
    }
    fill_circle(renderer, cx, cy, 13, 225, 232, 245, 255);
    fill_circle(renderer, cx, cy, 6, 14, 18, 26, 255);
}

static void draw_picker(SDL_Renderer *renderer, int win_w, int win_h,
                        const int channels[CAM_COUNT], Camera cameras[],
                        RenderCache *cache, const char *error)
{
    PickerLayout lay;
    picker_layout(win_w, win_h, &lay);
    int s = lay.scale;

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);

    SDL_Rect header = { 0, 0, win_w, lay.header_h };
    SDL_SetRenderDrawColor(renderer, 16, 20, 28, 255);
    SDL_RenderFillRect(renderer, &header);
    SDL_Rect footer = { 0, win_h - lay.footer_h, win_w, lay.footer_h };
    SDL_RenderFillRect(renderer, &footer);

    int title_scale = s + 1;
    draw_text(renderer, 24, 10, title_scale, "WYBIERZ KAMERY", 245, 248, 255);
    draw_text(renderer, 26, 10 + 7 * title_scale + 8, 2,
              "KLIKNIJ KAFELEK, ZEBY WLACZYC LUB WYLACZYC KAMERE",
              150, 165, 190);

    int selected = 0;
    for (int i = 0; i < CAM_COUNT; i++) {
        if (channels[i]) {
            selected++;
        }
    }
    char count_text[32];
    snprintf(count_text, sizeof(count_text), "WYBRANE: %d/%d", selected,
             CAM_COUNT);
    int cw = text_width(count_text, 2);
    draw_text(renderer, win_w - 24 - cw, 14, 2, count_text, 235, 238, 245);

    for (int i = 0; i < CAM_COUNT; i++) {
        SDL_Rect rect = lay.tiles[i];
        int on = channels[i] != 0;
        draw_camera_tile(renderer, cache, &cameras[i], &rect, 1);
        if (!on) {
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 150);
            SDL_RenderFillRect(renderer, &rect);
            int badge_scale = rect.w >= 500 ? 4 : 3;
            draw_channel_badge(renderer, i + 1, rect.x + 8, rect.y + 8,
                               badge_scale);
        }
        draw_outline(renderer, &rect, 4,
                     on ? 110 : 120,
                     on ? 240 : 120,
                     on ? 150 : 130);
        const char *state_label = on ? "WLACZONA" : "WYLACZONA";
        int ls = 2;
        while (ls > 1 && text_width(state_label, ls) > rect.w - 24) {
            ls--;
        }
        int tw = text_width(state_label, ls);
        int th = 7 * ls;
        int pad = 3 * ls;
        SDL_Rect chip = {
            rect.x + rect.w - tw - 2 * pad - 8,
            rect.y + 8,
            tw + 2 * pad,
            th + 2 * pad
        };
        if (chip.w > rect.w - 16) {
            chip.x = rect.x + 8;
        }
        SDL_SetRenderDrawColor(renderer,
                               on ? 10 : 50,
                               on ? 55 : 28,
                               on ? 30 : 10, 225);
        SDL_RenderFillRect(renderer, &chip);
        draw_text(renderer, chip.x + pad, chip.y + pad, ls, state_label,
                  on ? 130 : 255, on ? 255 : 195, on ? 160 : 95);
    }

    SDL_SetRenderDrawColor(renderer, 60, 70, 90, 255);
    SDL_Rect hline = { 0, lay.header_h - 2, win_w, 2 };
    SDL_RenderFillRect(renderer, &hline);
    SDL_Rect fline = { 0, win_h - lay.footer_h, win_w, 2 };
    SDL_RenderFillRect(renderer, &fline);

    const SDL_Rect *btns[2] = { &lay.apply_btn, &lay.cancel_btn };
    const char *btn_labels[2] = { "ZATWIERDZ", "ANULUJ" };
    for (int i = 0; i < 2; i++) {
        const SDL_Rect *b = btns[i];
        SDL_SetRenderDrawColor(renderer, 30,
                               i == 0 ? 70 : 40,
                               i == 0 ? 50 : 55, 255);
        SDL_RenderFillRect(renderer, b);
        draw_outline(renderer, b, 2,
                     i == 0 ? 100 : 80,
                     i == 0 ? 200 : 95,
                     i == 0 ? 140 : 120);
        int tw = text_width(btn_labels[i], s);
        int th = 7 * s;
        draw_text(renderer, b->x + (b->w - tw) / 2,
                  b->y + (b->h - th) / 2, s, btn_labels[i], 245, 248, 255);
    }

    if (error != NULL && error[0] != '\0') {
        int es = 2;
        while (es > 1 && text_width(error, es) > win_w - 48) {
            es--;
        }
        int ew = text_width(error, es);
        draw_text(renderer, (win_w - ew) / 2,
                  win_h - lay.footer_h - 7 * es - 12, es, error, 255, 95, 95);
    }

    const char *hint_left = "KLIK KAFELEK = WLACZ / WYLACZ";
    const char *hint_right = "ENTER = ZATWIERDZ  ESC = ANULUJ";
    int hs = 2;
    int left_space = lay.apply_btn.x - 24;
    int right_edge = lay.cancel_btn.x + lay.cancel_btn.w;
    int right_space = win_w - 24 - right_edge;
    while (hs > 1 && (text_width(hint_left, hs) > left_space ||
                      text_width(hint_right, hs) > right_space)) {
        hs--;
    }
    if (hs >= 1 && text_width(hint_left, hs) <= left_space &&
        text_width(hint_right, hs) <= right_space) {
        int ty = win_h - lay.footer_h + (lay.footer_h - 7 * hs) / 2;
        draw_text(renderer, 24, ty, hs, hint_left, 150, 165, 190);
        int rw = text_width(hint_right, hs);
        draw_text(renderer, win_w - 24 - rw, ty, hs, hint_right, 150, 165, 190);
    }
}

enum {
    PICKER_NONE = 0,
    PICKER_APPLY,
    PICKER_CANCEL
};

static int picker_handle_event(const SDL_Event *ev, int channels[CAM_COUNT],
                               char *error, size_t error_sz,
                               int win_w, int win_h)
{
    if (ev->type == SDL_KEYDOWN) {
        if (ev->key.repeat) {
            return PICKER_NONE;
        }
        SDL_Keycode key = ev->key.keysym.sym;
        int idx = -1;
        if (key >= SDLK_1 && key <= SDLK_8) {
            idx = (int)(key - SDLK_1);
        } else if (key >= SDLK_KP_1 && key <= SDLK_KP_8) {
            idx = (int)(key - SDLK_KP_1);
        }
        if (idx >= 0) {
            channels[idx] = !channels[idx];
            if (error != NULL && error_sz > 0) {
                error[0] = '\0';
            }
            return PICKER_NONE;
        }
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            return PICKER_APPLY;
        }
        if (key == SDLK_ESCAPE) {
            return PICKER_CANCEL;
        }
        return PICKER_NONE;
    }
    if (ev->type == SDL_MOUSEBUTTONDOWN && ev->button.button == SDL_BUTTON_LEFT) {
        PickerLayout lay;
        picker_layout(win_w, win_h, &lay);
        int x = ev->button.x;
        int y = ev->button.y;
        for (int i = 0; i < CAM_COUNT; i++) {
            if (point_in_rect(x, y, &lay.tiles[i])) {
                channels[i] = !channels[i];
                if (error != NULL && error_sz > 0) {
                    error[0] = '\0';
                }
                return PICKER_NONE;
            }
        }
        if (point_in_rect(x, y, &lay.apply_btn)) {
            return PICKER_APPLY;
        }
        if (point_in_rect(x, y, &lay.cancel_btn)) {
            return PICKER_CANCEL;
        }
    }
    return PICKER_NONE;
}

/* ------------------------------------------------------------------ */
/* Główna funkcja                                                      */
/* ------------------------------------------------------------------ */

static const char *home_directory(void)
{
    const char *home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
        return home;
    }
    struct passwd *pw = getpwuid(getuid());
    if (pw != NULL && pw->pw_dir != NULL && pw->pw_dir[0] != '\0') {
        return pw->pw_dir;
    }
    return ".";
}

static int expand_path(const char *path, char *out, size_t outsz)
{
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        int n = snprintf(out, outsz, "%s%s", home_directory(), path + 1);
        return (n > 0 && (size_t)n < outsz) ? 0 : -1;
    }
    int n = snprintf(out, outsz, "%s", path);
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

static void usage(const char *prog)
{
    printf("Użycie: %s [opcje]\n", prog);
    printf("  --config PLIK       plik config.json (domyślnie ~/.config/nvr-viewer/config.json)\n");
    printf("  --stream sub|main   sub = podstrumień 02 (domyślnie), main = strumień główny 01\n");
    printf("  --timeout SEKUNDY   timeout połączenia RTSP (domyślnie 5)\n");
    printf("  --snapshot PLIK     zapisz zrzut okna do BMP i zakończ (test działania)\n");
    printf("  --snapshot-delay N  opóźnienie zrzutu w sekundach (domyślnie 3)\n");
    printf("  --windowed          uruchom w oknie zamiast pełnego ekranu\n");
    printf("  --ask               pokaż okno adresu i logowania przed połączeniem\n");
    printf("  --no-login          pomiń okno logowania (od razu podgląd, np. do testu UI)\n");
    printf("  -h, --help          ta pomoc\n\n");
    printf("W oknie: liczba okien zależy od liczby wybranych kamer (ustawia się\n");
    printf("automatycznie). Zębatka w prawym górnym rogu (albo K) wybiera kamery,\n");
    printf("kliknięcie powiększa kamerę, przeciągnięcie kafelka zamienia kamery\n");
    printf("miejscami, Esc wraca do siatki, F11 przełącza pełny ekran, H pokazuje\n");
    printf("pomoc, C otwiera okno adresu i logowania, Q zamyka program.\n");
}

int main(int argc, char **argv)
{
    const char *config_arg = NULL;
    const char *stream = "sub";
    const char *snapshot_arg = NULL;
    int timeout_sec = 5;
    int snapshot_delay = 3;
    int start_windowed = 0;
    int ask = 0;
    int skip_login = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "BŁĄD: --config wymaga ścieżki pliku.\n");
                return 2;
            }
            config_arg = argv[++i];
        } else if (strcmp(argv[i], "--stream") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "BŁĄD: --stream wymaga wartości sub albo main.\n");
                return 2;
            }
            stream = argv[++i];
            if (strcmp(stream, "sub") != 0 && strcmp(stream, "main") != 0) {
                fprintf(stderr, "BŁĄD: --stream musi mieć wartość sub albo main.\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--timeout") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "BŁĄD: --timeout wymaga liczby sekund.\n");
                return 2;
            }
            char *end = NULL;
            long value = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value < 1 || value > 60) {
                fprintf(stderr, "BŁĄD: --timeout musi być liczbą od 1 do 60.\n");
                return 2;
            }
            timeout_sec = (int)value;
        } else if (strcmp(argv[i], "--snapshot") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "BŁĄD: --snapshot wymaga ścieżki pliku BMP.\n");
                return 2;
            }
            snapshot_arg = argv[++i];
        } else if (strcmp(argv[i], "--snapshot-delay") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "BŁĄD: --snapshot-delay wymaga liczby sekund.\n");
                return 2;
            }
            char *end = NULL;
            long value = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value < 1 || value > 60) {
                fprintf(stderr, "BŁĄD: --snapshot-delay musi być liczbą od 1 do 60.\n");
                return 2;
            }
            snapshot_delay = (int)value;
        } else if (strcmp(argv[i], "--windowed") == 0) {
            start_windowed = 1;
        } else if (strcmp(argv[i], "--ask") == 0) {
            ask = 1;
        } else if (strcmp(argv[i], "--no-login") == 0) {
            skip_login = 1;
        } else {
            fprintf(stderr, "BŁĄD: nieznana opcja: %s (użyj --help)\n", argv[i]);
            return 2;
        }
    }

    char snapshot_path[1024];
    snapshot_path[0] = '\0';
    if (snapshot_arg != NULL &&
        expand_path(snapshot_arg, snapshot_path, sizeof(snapshot_path)) != 0) {
        fprintf(stderr, "BŁĄD: ścieżka zrzutu ekranu jest zbyt długa.\n");
        return 2;
    }

    char config_path[1024];
    if (config_arg == NULL) {
        char default_path[1024];
        int n = snprintf(default_path, sizeof(default_path),
                         "%s/.config/nvr-viewer/config.json", home_directory());
        if (n < 0 || (size_t)n >= sizeof(default_path) ||
            expand_path(default_path, config_path, sizeof(config_path)) != 0) {
            fprintf(stderr, "BŁĄD: ścieżka konfiguracji jest zbyt długa.\n");
            return 2;
        }
    } else if (expand_path(config_arg, config_path, sizeof(config_path)) != 0) {
        fprintf(stderr, "BŁĄD: ścieżka konfiguracji jest zbyt długa.\n");
        return 2;
    }

    Config cfg;
    if (load_config(config_path, &cfg) != 0) {
        secure_zero(cfg.password, sizeof(cfg.password));
        return 2;
    }

    char settings_path[1024];
    settings_path[0] = '\0';
    if (settings_path_for_config(config_path, settings_path,
                                 sizeof(settings_path)) != 0) {
        settings_path[0] = '\0';
    }
    SavedSettings saved;
    int has_saved = (load_saved_settings(settings_path, &saved) == 0 &&
                     saved.present);

    ConnectionForm form;
    form_init(&form, &cfg, has_saved ? &saved : NULL);
    secure_zero(cfg.password, sizeof(cfg.password));
    secure_zero(saved.password, sizeof(saved.password));

    av_log_set_level(AV_LOG_QUIET);
    avformat_network_init();

    static Camera cameras[CAM_COUNT];
    int started[CAM_COUNT];
    memset(started, 0, sizeof(started));

    for (int i = 0; i < CAM_COUNT; i++) {
        Camera *cam = &cameras[i];
        memset(cam, 0, sizeof(*cam));
        cam->channel = i + 1;
        cam->port = form_port_value(&form);
        cam->timeout_sec = timeout_sec;
        snprintf(cam->host, sizeof(cam->host), "%s", form.host);
        snprintf(cam->username, sizeof(cam->username), "%s", form.username);
        snprintf(cam->suffix, sizeof(cam->suffix), "%s",
                 strcmp(stream, "main") == 0 ? "01" : "02");
        pthread_mutex_init(&cam->lock, NULL);
        atomic_init(&cam->stop, 0);
        atomic_init(&cam->state, 0);
        snprintf(cam->status, sizeof(cam->status), "brak w konfiguracji");
    }

    int active_count = 0;
    for (int i = 0; i < CAM_COUNT; i++) {
        if (!form.channels[i]) {
            continue;
        }
        int ch = i + 1;
        Camera *cam = &cameras[ch - 1];
        if (atomic_load(&cam->state) == 1) {
            continue;
        }
        snprintf(cam->password, sizeof(cam->password), "%s", form.password);
        snprintf(cam->status, sizeof(cam->status), "łączenie...");
        atomic_store(&cam->state, 1);
        active_count++;
    }
    int slot_channel[CAM_COUNT];
    memset(slot_channel, 0, sizeof(slot_channel));
    build_slot_channels(form.channels, slot_channel);

    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_VIDEO_HIGHDPI_DISABLED, "1");
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "BŁĄD SDL: %s\n", SDL_GetError());
        for (int i = 0; i < CAM_COUNT; i++) {
            secure_zero(cameras[i].password, sizeof(cameras[i].password));
        }
        secure_zero(form.password, sizeof(form.password));
        return 1;
    }
    SDL_DisableScreenSaver();

    SDL_Window *window;
    int fullscreen;
    if (start_windowed) {
        window = SDL_CreateWindow("Kamery NVR",
                                  SDL_WINDOWPOS_CENTERED,
                                  SDL_WINDOWPOS_CENTERED,
                                  1360, 768,
                                  SDL_WINDOW_RESIZABLE);
        fullscreen = 0;
    } else {
        window = SDL_CreateWindow("Kamery NVR",
                                  SDL_WINDOWPOS_UNDEFINED,
                                  SDL_WINDOWPOS_UNDEFINED,
                                  1360, 768,
                                  SDL_WINDOW_FULLSCREEN_DESKTOP |
                                      SDL_WINDOW_RESIZABLE);
        fullscreen = 1;
        if (window == NULL) {
            window = SDL_CreateWindow("Kamery NVR",
                                      SDL_WINDOWPOS_CENTERED,
                                      SDL_WINDOWPOS_CENTERED,
                                      1280, 720,
                                      SDL_WINDOW_RESIZABLE);
            fullscreen = 0;
        }
    }
    if (window == NULL) {
        fprintf(stderr, "BŁĄD SDL: nie mogę utworzyć okna: %s\n", SDL_GetError());
        SDL_Quit();
        for (int i = 0; i < CAM_COUNT; i++) {
            secure_zero(cameras[i].password, sizeof(cameras[i].password));
        }
        secure_zero(form.password, sizeof(form.password));
        return 1;
    }

    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1,
                                                SDL_RENDERER_ACCELERATED |
                                                    SDL_RENDERER_PRESENTVSYNC);
    if (renderer == NULL) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (renderer == NULL) {
        fprintf(stderr, "BŁĄD SDL: nie mogę utworzyć renderera: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        for (int i = 0; i < CAM_COUNT; i++) {
            secure_zero(cameras[i].password, sizeof(cameras[i].password));
        }
        secure_zero(form.password, sizeof(form.password));
        return 1;
    }

    int dialog_open = (!skip_login && (ask || has_saved)) ? 1 : 0;
    if (dialog_open) {
        SDL_StartTextInput();
    } else {
        start_configured_cameras(cameras, started);
    }

    print_connection_info(&cameras[0], active_count, stream);
    printf("W oknie: zebatka w prawym gornym rogu (albo K) wybiera kamery - liczba okien ustawia sie automatycznie; klikniecie powieksza, przeciagniecie kafelka zamienia kamery, Esc wraca, F11 pelny ekran, C adres/logowanie, H pomoc, Q wyjscie\n");
    fflush(stdout);

    RenderCache cache;
    memset(&cache, 0, sizeof(cache));
    int focused_channel = 0;
    int running = 1;
    Uint32 start_ticks = SDL_GetTicks();
    Uint32 hint_deadline = start_ticks + 12000;
    Uint32 last_title = 0;
    int show_hint = 1;
    DragState drag;
    memset(&drag, 0, sizeof(drag));
    char toast[64] = "";
    Uint32 toast_until = 0;
    int picker_open = 0;
    int picker_channels[CAM_COUNT];
    memset(picker_channels, 0, sizeof(picker_channels));
    char picker_error[160] = "";

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = 0;
                break;
            }
            if (dialog_open) {
                int dw = 0;
                int dh = 0;
                SDL_GetRendererOutputSize(renderer, &dw, &dh);
                int action = dialog_handle_event(&ev, &form, dw, dh);
                if (action == DIALOG_APPLY) {
                    if (form_validate(&form)) {
                        if (save_saved_settings(settings_path, form.host,
                                                form_port_value(&form),
                                                form.username,
                                                form.password,
                                                form.channels) == 0) {
                            printf("ustawienia GUI zapisane "
                                   "(hasło ukryte w pliku)\n");
                        } else {
                            fprintf(stderr, "UWAGA: nie udało się zapisać "
                                            "ustawień GUI.\n");
                        }
                        fflush(stdout);
                        stop_camera_threads(cameras, started);
                        active_count = configure_and_start_cameras(
                            cameras, started, &form, timeout_sec, stream);
                        build_slot_channels(form.channels, slot_channel);
                        dialog_open = 0;
                        SDL_StopTextInput();
                        focused_channel = 0;
                        drag_reset(&drag);
                        print_connection_info(&cameras[0], active_count, stream);
                    }
                } else if (action == DIALOG_CANCEL) {
                    dialog_open = 0;
                    SDL_StopTextInput();
                    if (!any_camera_started(started)) {
                        start_configured_cameras(cameras, started);
                        print_connection_info(&cameras[0], active_count,
                                              stream);
                    }
                }
                continue;
            }

            if (picker_open) {
                int ww = 0;
                int wh = 0;
                SDL_GetRendererOutputSize(renderer, &ww, &wh);
                int paction = picker_handle_event(&ev, picker_channels,
                                                  picker_error,
                                                  sizeof(picker_error), ww, wh);
                if (paction == PICKER_APPLY) {
                    int chosen = 0;
                    for (int i = 0; i < CAM_COUNT; i++) {
                        if (picker_channels[i]) {
                            chosen++;
                        }
                    }
                    if (chosen == 0) {
                        snprintf(picker_error, sizeof(picker_error),
                                 "ZAZNACZ PRZYNAJMNIEJ JEDNA KAMERE");
                    } else {
                        memcpy(form.channels, picker_channels,
                               sizeof(form.channels));
                        if (save_saved_settings(settings_path, form.host,
                                                form_port_value(&form),
                                                form.username, form.password,
                                                form.channels) == 0) {
                            printf("ustawienia GUI zapisane "
                                   "(wybor kamer)\n");
                        } else {
                            fprintf(stderr, "UWAGA: nie udało się zapisać "
                                            "ustawień GUI.\n");
                        }
                        printf("wybrano kamery:");
                        for (int i = 0; i < CAM_COUNT; i++) {
                            if (form.channels[i]) {
                                printf(" %d", i + 1);
                            }
                        }
                        printf("\n");
                        fflush(stdout);
                        drag_reset(&drag);
                        stop_cameras_not_selected(cameras, started,
                                                  form.channels);
                        active_count = chosen;
                        build_slot_channels(form.channels, slot_channel);
                        focused_channel = 0;
                        picker_open = 0;
                        snprintf(toast, sizeof(toast),
                                 "ZAPISANO WYBOR KAMER (%d/%d)", active_count,
                                 CAM_COUNT);
                        toast_until = SDL_GetTicks() + 2500;
                        print_connection_info(&cameras[0], active_count,
                                              stream);
                    }
                } else if (paction == PICKER_CANCEL) {
                    stop_cameras_not_selected(cameras, started,
                                              form.channels);
                    picker_open = 0;
                }
                continue;
            }

            if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                SDL_Keycode key = ev.key.keysym.sym;
                if (key == SDLK_q) {
                    running = 0;
                } else if (key == SDLK_ESCAPE) {
                    drag_reset(&drag);
                    if (focused_channel != 0) {
                        focused_channel = 0;
                    } else {
                        running = 0;
                    }
                } else if (key == SDLK_F11) {
                    drag_reset(&drag);
                    fullscreen = !fullscreen;
                    SDL_SetWindowFullscreen(window,
                                            fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    if (!fullscreen) {
                        SDL_SetWindowSize(window, 1360, 768);
                        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED,
                                              SDL_WINDOWPOS_CENTERED);
                    }
                } else if (key == SDLK_h) {
                    show_hint = !show_hint;
                    hint_deadline = 0;
                } else if (key == SDLK_c) {
                    drag_reset(&drag);
                    dialog_open = 1;
                    form.error[0] = '\0';
                    form.password_replace = 1;
                    SDL_StartTextInput();
                } else if (key == SDLK_k) {
                    drag_reset(&drag);
                    focused_channel = 0;
                    prepare_all_cameras_preview(cameras, started, &form,
                                                timeout_sec, stream);
                    memcpy(picker_channels, form.channels,
                           sizeof(picker_channels));
                    picker_error[0] = '\0';
                    picker_open = 1;
                }
            } else if (ev.type == SDL_MOUSEBUTTONDOWN &&
                       ev.button.button == SDL_BUTTON_LEFT) {
                int win_w = 0;
                int win_h = 0;
                SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
                drag_reset(&drag);
                SDL_Rect gear_btn = settings_button(win_w);
                if (point_in_rect(ev.button.x, ev.button.y, &gear_btn)) {
                    focused_channel = 0;
                    prepare_all_cameras_preview(cameras, started, &form,
                                                timeout_sec, stream);
                    memcpy(picker_channels, form.channels,
                           sizeof(picker_channels));
                    picker_error[0] = '\0';
                    picker_open = 1;
                } else if (focused_channel != 0) {
                    focused_channel = 0;
                } else {
                    SDL_Rect full = { 0, 0, win_w, win_h };
                    SDL_Rect tiles[CAM_COUNT];
                    int count = compute_grid_tiles(active_count, &full, tiles);
                    int slot = tile_at_position(tiles, count,
                                                ev.button.x, ev.button.y);
                    if (slot >= 1 && slot <= count) {
                        int ch = slot_channel[slot - 1];
                        if (ch >= 1 && ch <= CAM_COUNT &&
                            atomic_load(&cameras[ch - 1].state) != 0) {
                            drag.active = 1;
                            drag.slot = slot;
                            drag.start_x = ev.button.x;
                            drag.start_y = ev.button.y;
                            drag.x = ev.button.x;
                            drag.y = ev.button.y;
                            drag.hover = slot;
                        }
                    }
                }
            } else if (ev.type == SDL_MOUSEMOTION && drag.active) {
                if ((ev.motion.state & SDL_BUTTON_LMASK) == 0) {
                    drag_reset(&drag);
                } else {
                    drag.x = ev.motion.x;
                    drag.y = ev.motion.y;
                    int dx = drag.x - drag.start_x;
                    int dy = drag.y - drag.start_y;
                    if (dx < 0) {
                        dx = -dx;
                    }
                    if (dy < 0) {
                        dy = -dy;
                    }
                    if (!drag.dragging && dx + dy >= 10) {
                        drag.dragging = 1;
                    }
                    if (drag.dragging) {
                        int win_w = 0;
                        int win_h = 0;
                        SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
                        SDL_Rect full = { 0, 0, win_w, win_h };
                        SDL_Rect tiles[CAM_COUNT];
                        int count = compute_grid_tiles(active_count, &full,
                                                       tiles);
                        drag.hover = tile_at_position(tiles, count,
                                                      drag.x, drag.y);
                    }
                }
            } else if (ev.type == SDL_MOUSEBUTTONUP &&
                       ev.button.button == SDL_BUTTON_LEFT && drag.active) {
                int win_w = 0;
                int win_h = 0;
                SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
                SDL_Rect full = { 0, 0, win_w, win_h };
                SDL_Rect tiles[CAM_COUNT];
                int count = compute_grid_tiles(active_count, &full, tiles);
                int target = 0;
                if (drag.dragging) {
                    target = tile_at_position(tiles, count,
                                              ev.button.x, ev.button.y);
                }
                int swapped = 0;
                if (target >= 1 && target <= count && target != drag.slot) {
                    int a_ch = slot_channel[drag.slot - 1];
                    int b_ch = slot_channel[target - 1];
                    int a_ok = a_ch >= 1 && a_ch <= CAM_COUNT &&
                               atomic_load(&cameras[a_ch - 1].state) != 0;
                    int b_ok = b_ch >= 1 && b_ch <= CAM_COUNT &&
                               atomic_load(&cameras[b_ch - 1].state) != 0;
                    if (a_ok && b_ok) {
                        slot_channel[drag.slot - 1] = b_ch;
                        slot_channel[target - 1] = a_ch;
                        snprintf(toast, sizeof(toast),
                                 "ZAMIANA: KAMERA %d <-> %d", a_ch, b_ch);
                        toast_until = SDL_GetTicks() + 2500;
                        printf("zamiana miejsc: kamera %d <-> %d\n",
                               a_ch, b_ch);
                        fflush(stdout);
                        swapped = 1;
                    }
                }
                if (!swapped && (target == 0 || target == drag.slot)) {
                    int ch = slot_channel[drag.slot - 1];
                    if (ch >= 1 && ch <= CAM_COUNT &&
                        atomic_load(&cameras[ch - 1].state) != 0) {
                        focused_channel = ch;
                    }
                }
                drag_reset(&drag);
            }
        }

        int win_w = 0;
        int win_h = 0;
        SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
        Uint32 now = SDL_GetTicks();
        if (now - last_title >= 1000) {
            int online = 0;
            for (int i = 0; i < CAM_COUNT; i++) {
                if (form.channels[i] &&
                    atomic_load(&cameras[i].state) == 2) {
                    online++;
                }
            }
            char title[128];
            snprintf(title, sizeof(title), "Kamery NVR - %d/%d", online, active_count);
            SDL_SetWindowTitle(window, title);
            last_title = now;
        }
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);

        if (focused_channel >= 1 && focused_channel <= CAM_COUNT) {
            SDL_Rect full = { 0, 0, win_w, win_h };
            draw_camera_tile(renderer, &cache, &cameras[focused_channel - 1],
                             &full, 1);
        } else {
            SDL_Rect full = { 0, 0, win_w, win_h };
            SDL_Rect tiles[CAM_COUNT];
            int count = compute_grid_tiles(active_count, &full, tiles);
            for (int i = 0; i < count; i++) {
                int ch = slot_channel[i];
                if (ch >= 1 && ch <= CAM_COUNT) {
                    draw_camera_tile(renderer, &cache, &cameras[ch - 1],
                                     &tiles[i], 1);
                }
            }
            draw_swap_overlay(renderer, tiles, count, &drag);
        }

        if (show_hint && (hint_deadline == 0 || now < hint_deadline)) {
            const char *hint =
                "ZEBATKA = KAMERY  KLIK = POWIEKSZ  ESC = SIATKA  Q = WYJSCIE";
            int scale = 2;
            if (text_width(hint, scale) > win_w - 40) {
                scale = 1;
            }
            int tw = text_width(hint, scale);
            int th = 7 * scale;
            int pad = 8;
            int bw = tw + 2 * pad;
            int bh = th + 2 * pad;
            if (bw > win_w) {
                bw = win_w;
            }
            int bx = (win_w - bw) / 2;
            int by = win_h - bh - 12;
            SDL_Rect bg = { bx, by, bw, bh };
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 190);
            SDL_RenderFillRect(renderer, &bg);
            draw_text(renderer, bx + pad, by + pad, scale, hint, 235, 238, 245);
        }

        if (toast_until != 0 && now < toast_until && !dialog_open) {
            int ts = 2;
            while (ts > 1 && text_width(toast, ts) > win_w - 40) {
                ts--;
            }
            int tw = text_width(toast, ts);
            int th = 7 * ts;
            int pad = 7;
            int bx = (win_w - tw) / 2 - pad;
            int by = 12;
            SDL_Rect bg = { bx, by, tw + 2 * pad, th + 2 * pad };
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 10, 60, 30, 220);
            SDL_RenderFillRect(renderer, &bg);
            draw_text(renderer, bx + pad, by + pad, ts, toast, 130, 255, 160);
        }

        if (drag.active && drag.dragging && !dialog_open) {
            int ch = slot_channel[drag.slot - 1];
            char drag_text[64];
            snprintf(drag_text, sizeof(drag_text),
                     "KAMERA %d - UPUSC = ZAMIANA", ch);
            int ds = 2;
            while (ds > 1 && text_width(drag_text, ds) > win_w - 40) {
                ds--;
            }
            int tw = text_width(drag_text, ds);
            int th = 7 * ds;
            int pad = 6;
            int bx = drag.x + 18;
            int by = drag.y + 18;
            if (bx + tw + 2 * pad > win_w - 4) {
                bx = win_w - tw - 2 * pad - 4;
            }
            if (by + th + 2 * pad > win_h - 4) {
                by = drag.y - th - 2 * pad - 12;
            }
            if (bx < 4) {
                bx = 4;
            }
            if (by < 4) {
                by = 4;
            }
            SDL_Rect bg = { bx, by, tw + 2 * pad, th + 2 * pad };
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 210);
            SDL_RenderFillRect(renderer, &bg);
            draw_text(renderer, bx + pad, by + pad, ds, drag_text,
                      255, 225, 120);
        }

        if (focused_channel != 0) {
            draw_chip(renderer, 12, win_h - 12 - (7 * 2 + 6 * 2), 2,
                      "ESC = SIATKA", 235, 238, 245);
        }

        if (dialog_open) {
            draw_dialog(renderer, win_w, win_h, &form);
        } else if (picker_open) {
            draw_picker(renderer, win_w, win_h, picker_channels, cameras,
                        &cache, picker_error);
        } else {
            SDL_Rect gear_btn = settings_button(win_w);
            draw_gear_button(renderer, &gear_btn);
        }

        if (snapshot_path[0] != '\0' &&
            now - start_ticks >= (Uint32)(snapshot_delay * 1000)) {
            SDL_Surface *shot = SDL_CreateRGBSurfaceWithFormat(
                0, win_w, win_h, 32, SDL_PIXELFORMAT_ARGB8888);
            if (shot != NULL) {
                if (SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_ARGB8888,
                                         shot->pixels, shot->pitch) == 0) {
                    if (SDL_SaveBMP(shot, snapshot_path) == 0) {
                        printf("zrzut ekranu zapisany: %s\n", snapshot_path);
                    } else {
                        fprintf(stderr, "BŁĄD: nie mogę zapisać zrzutu: %s\n",
                                SDL_GetError());
                    }
                } else {
                    fprintf(stderr, "BŁĄD: nie mogę odczytać obrazu: %s\n",
                            SDL_GetError());
                }
                SDL_FreeSurface(shot);
            }
            fflush(stdout);
            running = 0;
        }
        SDL_RenderPresent(renderer);
        SDL_Delay(5);
    }

    stop_camera_threads(cameras, started);
    SDL_StopTextInput();
    secure_zero(form.password, sizeof(form.password));
    for (int i = 0; i < CAM_COUNT; i++) {
        if (cache.tex[i] != NULL) {
            SDL_DestroyTexture(cache.tex[i]);
        }
        pthread_mutex_destroy(&cameras[i].lock);
        free(cameras[i].rgb);
        secure_zero(cameras[i].password, sizeof(cameras[i].password));
    }
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    avformat_network_deinit();
    return 0;
}
