/*
 * kamera.c — prosty test połączenia z kanałami RTSP rejestratora Hikvision.
 *
 * Program czyta dane NVR z config.json (domyślnie
 * ~/.config/nvr-viewer/config.json), łączy się z każdym kanałem przez RTSP
 * (DESCRIBE z uwierzytelnianiem Basic/Digest) i wypisuje w konsoli, czy strumień
 * odpowiada. Brak GUI, brak dekodowania obrazu, brak zapisu na dysk.
 *
 * Hasło nie jest nigdzie wypisywane ani przekazywane w argumentach procesu.
 *
 * Budowanie:
 *   cc -O2 -std=c11 -Wall -Wextra -o kamera kamera.c
 *
 * Użycie:
 *   ./kamera [--config PLIK] [--stream sub|main] [--timeout SEKUNDY]
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <pwd.h>

#define MAX_CHANNELS 32
#define MAX_HOST 128
#define MAX_USER 128
#define MAX_PASS 256
#define MAX_PATH 256
#define RESP_MAX (256 * 1024)

/* ------------------------------------------------------------------ */
/* Mały parser JSON potrzebny tylko do odczytu config.json             */
/* ------------------------------------------------------------------ */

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

/* Zwraca 0 przy sukcesie. out może być NULL (wtedy tylko pomija string). */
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
    j->pos++; /* { */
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
    j->pos++; /* [ */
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

/* ------------------------------------------------------------------ */
/* Konfiguracja                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char host[MAX_HOST];
    int port;
    char username[MAX_USER];
    char password[MAX_PASS];
    int channels[MAX_CHANNELS];
    int channel_count;
} Config;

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
        for (int ch = 1; ch <= 8; ch++) {
            config_add_channel(cfg, ch);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* MD5 (RFC 1321) — potrzebny do uwierzytelniania Digest               */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t state[4];
    uint64_t bit_count;
    unsigned char buffer[64];
} Md5;

static uint32_t md5_rotl(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32 - n));
}

static void md5_transform(Md5 *ctx, const unsigned char block[64])
{
    static const uint32_t K[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
    };
    static const unsigned S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = (uint32_t)block[i * 4]
             | ((uint32_t)block[i * 4 + 1] << 8)
             | ((uint32_t)block[i * 4 + 2] << 16)
             | ((uint32_t)block[i * 4 + 3] << 24);
    }
    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];

    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + md5_rotl(a + f + K[i] + m[g], S[i]);
        a = tmp;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
}

static void md5_init(Md5 *ctx)
{
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu;
    ctx->state[3] = 0x10325476u;
    ctx->bit_count = 0;
}

static void md5_update(Md5 *ctx, const unsigned char *data, size_t len)
{
    size_t index = (size_t)((ctx->bit_count / 8) % 64);
    ctx->bit_count += (uint64_t)len * 8;
    size_t part = 64 - index;
    size_t i = 0;
    if (len >= part) {
        memcpy(&ctx->buffer[index], data, part);
        md5_transform(ctx, ctx->buffer);
        for (i = part; i + 64 <= len; i += 64) {
            unsigned char block[64];
            memcpy(block, data + i, 64);
            md5_transform(ctx, block);
        }
        index = 0;
    }
    if (i < len) {
        memcpy(&ctx->buffer[index], data + i, len - i);
    }
}

static void md5_final(Md5 *ctx, unsigned char digest[16])
{
    unsigned char bits[8];
    uint64_t count = ctx->bit_count;
    for (int i = 0; i < 8; i++) {
        bits[i] = (unsigned char)(count >> (8 * i));
    }
    unsigned char pad = 0x80;
    md5_update(ctx, &pad, 1);
    unsigned char zero = 0;
    while ((ctx->bit_count % 512) != 448) {
        md5_update(ctx, &zero, 1);
    }
    md5_update(ctx, bits, 8);
    for (int i = 0; i < 4; i++) {
        digest[i * 4] = (unsigned char)(ctx->state[i] & 0xFF);
        digest[i * 4 + 1] = (unsigned char)((ctx->state[i] >> 8) & 0xFF);
        digest[i * 4 + 2] = (unsigned char)((ctx->state[i] >> 16) & 0xFF);
        digest[i * 4 + 3] = (unsigned char)((ctx->state[i] >> 24) & 0xFF);
    }
}

static void md5_hex(const char *text, char out[33])
{
    static const char hex[] = "0123456789abcdef";
    Md5 ctx;
    unsigned char digest[16];
    md5_init(&ctx);
    md5_update(&ctx, (const unsigned char *)text, strlen(text));
    md5_final(&ctx, digest);
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[32] = '\0';
}

/* ------------------------------------------------------------------ */
/* Base64 — do uwierzytelniania Basic                                  */
/* ------------------------------------------------------------------ */

static void base64_encode(const unsigned char *in, size_t len, char *out, size_t outsz)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t used = 0;
    size_t i = 0;
    while (i + 3 <= len) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];
        char chunk[4] = {
            b64[(v >> 18) & 63], b64[(v >> 12) & 63],
            b64[(v >> 6) & 63], b64[v & 63]
        };
        for (int k = 0; k < 4; k++) {
            if (out != NULL && outsz > 0 && used + 1 < outsz) {
                out[used] = chunk[k];
            }
            used++;
        }
        i += 3;
    }
    if (i < len) {
        unsigned v = (unsigned)in[i] << 16;
        int rest = (int)(len - i);
        if (rest == 2) {
            v |= (unsigned)in[i + 1] << 8;
        }
        char chunk[4] = {
            b64[(v >> 18) & 63],
            b64[(v >> 12) & 63],
            rest == 2 ? b64[(v >> 6) & 63] : '=',
            '='
        };
        for (int k = 0; k < 4; k++) {
            if (out != NULL && outsz > 0 && used + 1 < outsz) {
                out[used] = chunk[k];
            }
            used++;
        }
    }
    if (out != NULL && outsz > 0) {
        out[used < outsz ? used : outsz - 1] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* RTSP: uwierzytelnianie Basic / Digest                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int type; /* 0 = brak, 1 = Basic, 2 = Digest */
    char realm[160];
    char nonce[160];
    char opaque[160];
    char qop[64];
    char algorithm[32];
} AuthChallenge;

static void auth_copy_value(char *dst, size_t dstsz, const char *src, size_t srclen)
{
    if (dstsz == 0) {
        return;
    }
    size_t n = srclen < dstsz - 1 ? srclen : dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void parse_digest_params(const char *p, AuthChallenge *ch)
{
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *key_start = p;
        while (*p != '\0' && *p != '=' && *p != ',' && !isspace((unsigned char)*p)) {
            p++;
        }
        size_t key_len = (size_t)(p - key_start);
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '=') {
            while (*p != '\0' && *p != ',') {
                p++;
            }
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        char value[256];
        size_t value_len = 0;
        if (*p == '"') {
            p++;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') {
                    p++;
                }
                if (value_len + 1 < sizeof(value)) {
                    value[value_len++] = *p;
                }
                p++;
            }
            if (*p == '"') {
                p++;
            }
        } else {
            const char *vstart = p;
            while (*p != '\0' && *p != ',' && !isspace((unsigned char)*p)) {
                p++;
            }
            value_len = (size_t)(p - vstart);
            if (value_len >= sizeof(value)) {
                value_len = sizeof(value) - 1;
            }
            memcpy(value, vstart, value_len);
        }
        value[value_len] = '\0';
        if (key_len == 5 && strncasecmp(key_start, "realm", 5) == 0) {
            auth_copy_value(ch->realm, sizeof(ch->realm), value, value_len);
        } else if (key_len == 5 && strncasecmp(key_start, "nonce", 5) == 0) {
            auth_copy_value(ch->nonce, sizeof(ch->nonce), value, value_len);
        } else if (key_len == 6 && strncasecmp(key_start, "opaque", 6) == 0) {
            auth_copy_value(ch->opaque, sizeof(ch->opaque), value, value_len);
        } else if (key_len == 3 && strncasecmp(key_start, "qop", 3) == 0) {
            auth_copy_value(ch->qop, sizeof(ch->qop), value, value_len);
        } else if (key_len == 9 && strncasecmp(key_start, "algorithm", 9) == 0) {
            auth_copy_value(ch->algorithm, sizeof(ch->algorithm), value, value_len);
        }
    }
}

/* Zwraca 1, jeśli nagłówek został rozpoznany. Preferuje Digest. */
static int parse_www_authenticate(const char *value, AuthChallenge *ch)
{
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    if (strncasecmp(value, "Digest", 6) == 0 &&
        (value[6] == ' ' || value[6] == '\t')) {
        AuthChallenge tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.type = 2;
        parse_digest_params(value + 7, &tmp);
        if (tmp.nonce[0] != '\0') {
            *ch = tmp;
            return 1;
        }
        return 0;
    }
    if (strncasecmp(value, "Basic", 5) == 0 &&
        (value[5] == '\0' || value[5] == ' ' || value[5] == '\t')) {
        if (ch->type != 2) {
            memset(ch, 0, sizeof(*ch));
            ch->type = 1;
        }
        return 1;
    }
    return 0;
}

static int qop_accepts_auth(const char *qop)
{
    const char *p = qop;
    while (*p != '\0') {
        while (*p == ',' || *p == ' ' || *p == '\t') {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != ',' && *p != ' ' && *p != '\t') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 4 && strncasecmp(start, "auth", 4) == 0) {
            return 1;
        }
    }
    return 0;
}

static void escape_quoted(const char *src, char *dst, size_t dstsz)
{
    size_t used = 0;
    if (dstsz == 0) {
        return;
    }
    for (const char *p = src; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\') {
            if (used + 2 < dstsz) {
                dst[used++] = '\\';
                dst[used++] = *p;
            }
        } else if (used + 1 < dstsz) {
            dst[used++] = *p;
        }
    }
    dst[used] = '\0';
}

static int build_auth_header(const Config *cfg, const char *method,
                             const char *uri, const AuthChallenge *ch,
                             char *out, size_t outsz)
{
    if (ch->type == 0) {
        return 0;
    }
    if (ch->type == 1) {
        char credentials[600];
        int n = snprintf(credentials, sizeof(credentials), "%s:%s",
                         cfg->username, cfg->password);
        if (n < 0 || (size_t)n >= sizeof(credentials)) {
            return 0;
        }
        char encoded[1024];
        base64_encode((const unsigned char *)credentials, (size_t)n,
                      encoded, sizeof(encoded));
        int m = snprintf(out, outsz, "Basic %s", encoded);
        return (m > 0 && (size_t)m < outsz) ? 1 : 0;
    }

    if (ch->algorithm[0] != '\0' && strcasecmp(ch->algorithm, "MD5") != 0) {
        return -1;
    }

    char ha1_input[1024];
    char ha2_input[1024];
    int n = snprintf(ha1_input, sizeof(ha1_input), "%s:%s:%s",
                     cfg->username, ch->realm, cfg->password);
    if (n < 0 || (size_t)n >= sizeof(ha1_input)) {
        return 0;
    }
    n = snprintf(ha2_input, sizeof(ha2_input), "%s:%s", method, uri);
    if (n < 0 || (size_t)n >= sizeof(ha2_input)) {
        return 0;
    }
    char ha1[33];
    char ha2[33];
    md5_hex(ha1_input, ha1);
    md5_hex(ha2_input, ha2);

    int use_qop = qop_accepts_auth(ch->qop);

    char cnonce[32];
    snprintf(cnonce, sizeof(cnonce), "%08lx%08x",
             (unsigned long)time(NULL), (unsigned)getpid());
    const char *nc = "00000001";

    char response_input[1024];
    if (use_qop) {
        n = snprintf(response_input, sizeof(response_input),
                     "%s:%s:%s:%s:auth:%s", ha1, ch->nonce, nc, cnonce, ha2);
    } else {
        n = snprintf(response_input, sizeof(response_input),
                     "%s:%s:%s", ha1, ch->nonce, ha2);
    }
    if (n < 0 || (size_t)n >= sizeof(response_input)) {
        return 0;
    }
    char response[33];
    md5_hex(response_input, response);

    char user_esc[300];
    char realm_esc[320];
    char nonce_esc[320];
    char opaque_esc[320];
    escape_quoted(cfg->username, user_esc, sizeof(user_esc));
    escape_quoted(ch->realm, realm_esc, sizeof(realm_esc));
    escape_quoted(ch->nonce, nonce_esc, sizeof(nonce_esc));
    escape_quoted(ch->opaque, opaque_esc, sizeof(opaque_esc));

    int m;
    if (use_qop) {
        m = snprintf(out, outsz,
                     "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                     "uri=\"%s\", response=\"%s\", algorithm=MD5, qop=auth, "
                     "nc=%s, cnonce=\"%s\"%s%s",
                     user_esc, realm_esc, nonce_esc, uri, response, nc, cnonce,
                     ch->opaque[0] != '\0' ? ", opaque=\"" : "",
                     ch->opaque[0] != '\0' ? opaque_esc : "");
    } else {
        m = snprintf(out, outsz,
                     "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                     "uri=\"%s\", response=\"%s\", algorithm=MD5%s%s",
                     user_esc, realm_esc, nonce_esc, uri, response,
                     ch->opaque[0] != '\0' ? ", opaque=\"" : "",
                     ch->opaque[0] != '\0' ? opaque_esc : "");
    }
    if (m < 0 || (size_t)m >= outsz) {
        return 0;
    }
    if (ch->opaque[0] != '\0') {
        size_t len = strlen(out);
        if (len + 2 >= outsz) {
            return 0;
        }
        out[len++] = '"';
        out[len] = '\0';
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Połączenie TCP i RTSP DESCRIBE                                      */
/* ------------------------------------------------------------------ */

static int connect_tcp(const char *host, int port, int timeout_sec,
                       char *err, size_t errsz)
{
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        snprintf(err, errsz, "nie można rozwiązać adresu NVR: %s", gai_strerror(gai));
        return -1;
    }

    int fd = -1;
    int last_errno = 0;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        int s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s < 0) {
            last_errno = errno;
            continue;
        }
        int flags = fcntl(s, F_GETFL, 0);
        if (flags < 0) {
            flags = 0;
        }
        fcntl(s, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(s, rp->ai_addr, rp->ai_addrlen);
        if (rc < 0 && errno != EINPROGRESS) {
            last_errno = errno;
            close(s);
            continue;
        }
        if (rc < 0) {
            struct pollfd pfd;
            pfd.fd = s;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, timeout_sec * 1000);
            if (pr == 0) {
                last_errno = ETIMEDOUT;
                close(s);
                continue;
            }
            if (pr < 0) {
                last_errno = errno;
                close(s);
                continue;
            }
            int soerr = 0;
            socklen_t slen = sizeof(soerr);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0) {
                soerr = errno;
            }
            if (soerr != 0) {
                last_errno = soerr;
                close(s);
                continue;
            }
        }
        fcntl(s, F_SETFL, flags);
        struct timeval tv;
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        fd = s;
        break;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, errsz, "brak połączenia z %s:%d (%s)",
                 host, port,
                 last_errno == ETIMEDOUT ? "przekroczono czas" : strerror(last_errno));
        return -1;
    }
    return fd;
}

static int send_all(int fd, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static long find_content_length(const char *buf, size_t header_end)
{
    size_t pos = 0;
    while (pos < header_end) {
        const char *line = buf + pos;
        size_t remaining = header_end - pos;
        const char *eol = memchr(line, '\n', remaining);
        size_t linelen = eol != NULL ? (size_t)(eol - line) : remaining;
        if (linelen > 0 && line[linelen - 1] == '\r') {
            linelen--;
        }
        const char *name = "Content-Length:";
        size_t namelen = strlen(name);
        if (linelen > namelen && strncasecmp(line, name, namelen) == 0) {
            const char *v = line + namelen;
            while (v < line + linelen && (*v == ' ' || *v == '\t')) {
                v++;
            }
            char tmp[32];
            size_t n = 0;
            while (v < line + linelen && n + 1 < sizeof(tmp) &&
                   isdigit((unsigned char)*v)) {
                tmp[n++] = *v++;
            }
            tmp[n] = '\0';
            if (n > 0) {
                long val = strtol(tmp, NULL, 10);
                return val >= 0 ? val : 0;
            }
        }
        if (eol == NULL) {
            break;
        }
        pos = (size_t)(eol - buf) + 1;
    }
    return -1;
}

/* Zwraca długość całej odpowiedzi (nagłówki + ciało) lub -1. */
static long recv_response(int fd, char *buf, size_t cap, size_t *out_header_len)
{
    size_t used = 0;
    long content_len = -1;
    int headers_done = 0;
    size_t header_len = 0;

    for (;;) {
        if (used + 1 >= cap) {
            return -1;
        }
        ssize_t n = recv(fd, buf + used, cap - 1 - used, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
        buf[used] = '\0';
        if (!headers_done) {
            char *end = strstr(buf, "\r\n\r\n");
            if (end != NULL) {
                headers_done = 1;
                header_len = (size_t)(end - buf) + 4;
                long cl = find_content_length(buf, header_len);
                content_len = cl >= 0 ? cl : 0;
                if (header_len + (size_t)content_len >= cap) {
                    return -1;
                }
            }
        }
        if (headers_done && content_len >= 0) {
            if (used >= header_len + (size_t)content_len) {
                break;
            }
        }
    }
    if (!headers_done) {
        return -1;
    }
    buf[header_len + (size_t)content_len] = '\0';
    if (out_header_len != NULL) {
        *out_header_len = header_len;
    }
    return (long)(header_len + (size_t)content_len);
}

static int parse_status_code(const char *resp)
{
    if (strncmp(resp, "RTSP/", 5) != 0) {
        return -1;
    }
    const char *sp = strchr(resp, ' ');
    if (sp == NULL) {
        return -1;
    }
    while (*sp == ' ') {
        sp++;
    }
    if (!isdigit((unsigned char)*sp)) {
        return -1;
    }
    return atoi(sp);
}

static void parse_sdp_video_codec(const char *body, char *out, size_t outsz)
{
    if (outsz == 0) {
        return;
    }
    out[0] = '\0';
    int payload = -1;
    const char *line = body;
    while (*line != '\0') {
        const char *eol = strpbrk(line, "\r\n");
        size_t len = eol != NULL ? (size_t)(eol - line) : strlen(line);
        if (len >= 7 && strncmp(line, "m=video", 7) == 0) {
            const char *p = strstr(line, "RTP/AVP");
            if (p != NULL && p < line + len) {
                p += 7;
                while (p < line + len && isspace((unsigned char)*p)) {
                    p++;
                }
                payload = atoi(p);
            }
        }
        if (payload >= 0 && len > 9 && strncmp(line, "a=rtpmap:", 9) == 0) {
            const char *p = line + 9;
            char *end = NULL;
            long pt = strtol(p, &end, 10);
            if (end != p && pt == payload) {
                while (end < line + len && (*end == ' ' || *end == '\t')) {
                    end++;
                }
                const char *start = end;
                while (end < line + len && *end != '/' && *end != ' ' &&
                       *end != '\t' && *end != '\r' && *end != '\n') {
                    end++;
                }
                size_t n = (size_t)(end - start);
                if (n > 0) {
                    if (n >= outsz) {
                        n = outsz - 1;
                    }
                    memcpy(out, start, n);
                    out[n] = '\0';
                    return;
                }
            }
        }
        if (eol == NULL) {
            break;
        }
        line = eol + 1;
        while (*line == '\n') {
            line++;
        }
    }
}

typedef struct {
    int ok;
    char codec[64];
    char error[256];
} CheckResult;

static void check_channel(const Config *cfg, int channel, const char *suffix,
                          int timeout_sec, CheckResult *result)
{
    memset(result, 0, sizeof(*result));
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "/Streaming/Channels/%d%s", channel, suffix);
    char uri[MAX_PATH + MAX_HOST + 32];
    snprintf(uri, sizeof(uri), "rtsp://%s:%d%s", cfg->host, cfg->port, path);

    char err[256];
    int fd = connect_tcp(cfg->host, cfg->port, timeout_sec, err, sizeof(err));
    if (fd < 0) {
        snprintf(result->error, sizeof(result->error), "%s", err);
        return;
    }

    char *resp = malloc(RESP_MAX);
    if (resp == NULL) {
        close(fd);
        snprintf(result->error, sizeof(result->error), "brak pamięci");
        return;
    }

    AuthChallenge challenge;
    memset(&challenge, 0, sizeof(challenge));
    char auth_header[2048];
    auth_header[0] = '\0';
    int status = 0;
    int success = 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        char req[4096];
        int n;
        if (auth_header[0] != '\0') {
            n = snprintf(req, sizeof(req),
                         "DESCRIBE %s RTSP/1.0\r\n"
                         "CSeq: %d\r\n"
                         "User-Agent: kamera-c/1.0\r\n"
                         "Accept: application/sdp\r\n"
                         "Host: %s:%d\r\n"
                         "Authorization: %s\r\n\r\n",
                         uri, attempt + 1, cfg->host, cfg->port, auth_header);
        } else {
            n = snprintf(req, sizeof(req),
                         "DESCRIBE %s RTSP/1.0\r\n"
                         "CSeq: %d\r\n"
                         "User-Agent: kamera-c/1.0\r\n"
                         "Accept: application/sdp\r\n"
                         "Host: %s:%d\r\n\r\n",
                         uri, attempt + 1, cfg->host, cfg->port);
        }
        if (n < 0 || (size_t)n >= sizeof(req)) {
            snprintf(result->error, sizeof(result->error), "zbyt długie zapytanie RTSP");
            break;
        }
        if (send_all(fd, req, (size_t)n) != 0) {
            snprintf(result->error, sizeof(result->error), "błąd wysyłania zapytania RTSP");
            break;
        }
        size_t header_len = 0;
        long total = recv_response(fd, resp, RESP_MAX, &header_len);
        if (total < 0) {
            snprintf(result->error, sizeof(result->error),
                     "brak odpowiedzi RTSP (przekroczono czas?)");
            break;
        }
        status = parse_status_code(resp);
        if (status < 0) {
            snprintf(result->error, sizeof(result->error), "nieprawidłowa odpowiedź RTSP");
            break;
        }
        if (status == 200) {
            const char *body = resp + header_len;
            char codec[64];
            parse_sdp_video_codec(body, codec, sizeof(codec));
            snprintf(result->codec, sizeof(result->codec), "%s",
                     codec[0] != '\0' ? codec : "strumień wideo");
            success = 1;
            break;
        }
        if (status == 401 && attempt == 0) {
            size_t pos = 0;
            while (pos < header_len) {
                const char *line = resp + pos;
                size_t remaining = header_len - pos;
                const char *eol = memchr(line, '\n', remaining);
                size_t linelen = eol != NULL ? (size_t)(eol - line) : remaining;
                if (linelen > 0 && line[linelen - 1] == '\r') {
                    linelen--;
                }
                const char *hname = "WWW-Authenticate:";
                size_t hlen = strlen(hname);
                if (linelen > hlen && strncasecmp(line, hname, hlen) == 0) {
                    char value[512];
                    const char *v = line + hlen;
                    const char *vend = line + linelen;
                    while (v < vend && (*v == ' ' || *v == '\t')) {
                        v++;
                    }
                    size_t vn = (size_t)(vend - v);
                    if (vn >= sizeof(value)) {
                        vn = sizeof(value) - 1;
                    }
                    memcpy(value, v, vn);
                    value[vn] = '\0';
                    parse_www_authenticate(value, &challenge);
                }
                if (eol == NULL) {
                    break;
                }
                pos = (size_t)(eol - resp) + 1;
            }
            if (challenge.type == 0) {
                snprintf(result->error, sizeof(result->error),
                         "NVR wymaga logowania, ale nie przesłał danych uwierzytelnienia");
                break;
            }
            int built = build_auth_header(cfg, "DESCRIBE", uri, &challenge,
                                          auth_header, sizeof(auth_header));
            if (built < 0) {
                snprintf(result->error, sizeof(result->error),
                         "nieobsługiwany algorytm uwierzytelniania NVR");
                break;
            }
            if (built == 0) {
                snprintf(result->error, sizeof(result->error),
                         "nie udało się przygotować odpowiedzi uwierzytelnienia");
                break;
            }
            /* Niektóre rejestratory zamykają połączenie po 401 — dla pewności
             * ponownie łączymy się przed wysłaniem uwierzytelnionego zapytania. */
            close(fd);
            fd = connect_tcp(cfg->host, cfg->port, timeout_sec, err, sizeof(err));
            if (fd < 0) {
                snprintf(result->error, sizeof(result->error), "%s", err);
                break;
            }
            continue;
        }
        break;
    }

    if (success) {
        result->ok = 1;
    } else if (result->error[0] == '\0') {
        if (status == 401) {
            snprintf(result->error, sizeof(result->error),
                     "złe dane logowania (RTSP 401)");
        } else if (status == 403) {
            snprintf(result->error, sizeof(result->error), "brak dostępu (RTSP 403)");
        } else if (status == 404) {
            snprintf(result->error, sizeof(result->error),
                     "kanał nie istnieje (RTSP 404)");
        } else {
            snprintf(result->error, sizeof(result->error),
                     "NVR odpowiedział kodem RTSP %d", status);
        }
    }
    free(resp);
    close(fd);
}

/* ------------------------------------------------------------------ */
/* Narzędzia                                                           */
/* ------------------------------------------------------------------ */

static void secure_zero(void *ptr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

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
    printf("  --stream sub|main   strumień: sub = podstrumień (02, domyślnie), main = główny (01)\n");
    printf("  --timeout SEKUNDY   czas oczekiwania na połączenie/odpowiedź (domyślnie 5)\n");
    printf("  -h, --help          ta pomoc\n");
    printf("\nProgram łączy się z każdym kanałem NVR przez RTSP (DESCRIBE) i nic nie wyświetla.\n");
    printf("Kody wyjścia: 0 = wszystkie kanały OK, 1 = część kanałów nie odpowiada, 2 = błąd użycia/konfiguracji.\n");
}

int main(int argc, char **argv)
{
    const char *config_arg = NULL;
    const char *stream = "sub";
    int timeout_sec = 5;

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
        } else {
            fprintf(stderr, "BŁĄD: nieznana opcja: %s (użyj --help)\n", argv[i]);
            return 2;
        }
    }

    char default_path[1024];
    char config_path[1024];
    if (config_arg == NULL) {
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
        return 2;
    }

    const int is_main = strcmp(stream, "main") == 0;
    const char *suffix = is_main ? "01" : "02";
    const char *stream_label = is_main ? "główny (01)" : "podstrumień (02)";

    printf("Konfiguracja: %s\n", config_path);
    printf("NVR: %s:%d | kanały: %d | strumień: %s | timeout: %d s\n\n",
           cfg.host, cfg.port, cfg.channel_count, stream_label, timeout_sec);

    int ok_count = 0;
    for (int i = 0; i < cfg.channel_count; i++) {
        int channel = cfg.channels[i];
        CheckResult result;
        check_channel(&cfg, channel, suffix, timeout_sec, &result);
        if (result.ok) {
            ok_count++;
            printf("[%d] OK   kanał %-2d  %-17s  %s\n",
                   channel, channel, stream_label, result.codec);
        } else {
            printf("[%d] BŁĄD kanał %-2d  %-17s  %s\n",
                   channel, channel, stream_label, result.error);
        }
        fflush(stdout);
    }

    printf("\nPołączono: %d z %d kanałów.\n", ok_count, cfg.channel_count);
    secure_zero(cfg.password, sizeof(cfg.password));
    return ok_count == cfg.channel_count ? 0 : 1;
}
