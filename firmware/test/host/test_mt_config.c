/*
 * test_mt_config.c — host unit tests for the run-time config checks and
 * JSON (main/mt_config.c, docs/mt-control.md "Run-time config").
 *
 *   test/host/run.sh
 */

#include <stdio.h>
#include <string.h>

#include "mt_config.h"

static int s_checks = 0;
static int s_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        s_checks++;                                                       \
        if (!(cond)) {                                                    \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                 \
    } while (0)

#define CHECK_EQ_STR(got, want)                                           \
    do {                                                                  \
        s_checks++;                                                       \
        const char *_g = (got);                                           \
        const char *_w = (want);                                          \
        if (_g == NULL || strcmp(_g, _w) != 0) {                          \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s = \"%s\", want \"%s\"\n", __FILE__,    \
                   __LINE__, #got, _g ? _g : "(null)", _w);               \
        }                                                                 \
    } while (0)

static void ok(mt_cfg_key_t k, const char *v)
{
    const char *err = NULL;
    s_checks++;
    if (!mt_cfg_validate(k, v, &err)) {
        s_failures++;
        printf("FAIL validate(%s, \"%s\") -> \"%s\"\n", mt_cfg_key_name(k), v, err);
    }
}

static void bad(mt_cfg_key_t k, const char *v, const char *want)
{
    const char *err = NULL;
    s_checks++;
    if (mt_cfg_validate(k, v, &err)) {
        s_failures++;
        printf("FAIL validate(%s, \"%s\") accepted, want \"%s\"\n",
               mt_cfg_key_name(k), v, want);
        return;
    }
    CHECK_EQ_STR(err, want);
}

static void test_keys(void)
{
    CHECK(mt_cfg_key_find("wifi_ssid") == MT_CFG_WIFI_SSID);
    CHECK(mt_cfg_key_find("wifi_password") == MT_CFG_WIFI_PASSWORD);
    CHECK(mt_cfg_key_find("ip") == MT_CFG_IP);
    CHECK(mt_cfg_key_find("netmask") == MT_CFG_NETMASK);
    CHECK(mt_cfg_key_find("gateway") == MT_CFG_GATEWAY);
    CHECK(mt_cfg_key_find("dns") == MT_CFG_DNS);
    CHECK(mt_cfg_key_find("IP") == -1);
    CHECK(mt_cfg_key_find("mqtt_port") == -1);
    CHECK(mt_cfg_key_find("") == -1);
    CHECK(mt_cfg_key_find(NULL) == -1);
    CHECK(mt_cfg_key_name(MT_CFG_COUNT) == NULL);
    /* NVS keys are at most 15 chars. */
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        CHECK(strlen(mt_cfg_key_name((mt_cfg_key_t)k)) <= 15);
    }
}

static void test_ip4(void)
{
    unsigned char b[4];
    CHECK(mt_cfg_parse_ip4("192.168.125.30", b));
    CHECK(b[0] == 192 && b[1] == 168 && b[2] == 125 && b[3] == 30);
    CHECK(mt_cfg_parse_ip4("0.0.0.0", b));
    CHECK(mt_cfg_parse_ip4("255.255.255.255", b));
    CHECK(!mt_cfg_parse_ip4("256.1.1.1", b));
    CHECK(!mt_cfg_parse_ip4("1.2.3", b));
    CHECK(!mt_cfg_parse_ip4("1.2.3.4.5", b));
    CHECK(!mt_cfg_parse_ip4("1.2.3.", b));
    CHECK(!mt_cfg_parse_ip4(".1.2.3", b));
    CHECK(!mt_cfg_parse_ip4("1..2.3", b));
    CHECK(!mt_cfg_parse_ip4("01.2.3.4", b));
    CHECK(!mt_cfg_parse_ip4("1.2.3.4 ", b));
    CHECK(!mt_cfg_parse_ip4(" 1.2.3.4", b));
    CHECK(!mt_cfg_parse_ip4("+1.2.3.4", b));
    CHECK(!mt_cfg_parse_ip4("1.2.3.4x", b));
    CHECK(!mt_cfg_parse_ip4("1000.2.3.4", b));
    CHECK(!mt_cfg_parse_ip4("", b));
    CHECK(!mt_cfg_parse_ip4(NULL, b));
    CHECK(mt_cfg_parse_ip4("10.0.0.1", NULL));
}

static void test_validate(void)
{
    ok(MT_CFG_WIFI_SSID, "HoneyPot");
    ok(MT_CFG_WIFI_SSID, "");
    ok(MT_CFG_WIFI_SSID, "My Net with spaces");
    ok(MT_CFG_WIFI_SSID, "12345678901234567890123456789012"); /* 32 */
    bad(MT_CFG_WIFI_SSID, "123456789012345678901234567890123", "ssid too long");

    ok(MT_CFG_WIFI_PASSWORD, "");
    ok(MT_CFG_WIFI_PASSWORD, "12345678");
    ok(MT_CFG_WIFI_PASSWORD,
       "1234567890123456789012345678901234567890123456789012345678901234"); /* 64 */
    bad(MT_CFG_WIFI_PASSWORD, "1", "password too short");
    bad(MT_CFG_WIFI_PASSWORD, "1234567", "password too short");
    bad(MT_CFG_WIFI_PASSWORD,
        "12345678901234567890123456789012345678901234567890123456789012345",
        "password too long");

    ok(MT_CFG_IP, "192.168.125.30");
    ok(MT_CFG_IP, "dhcp");
    bad(MT_CFG_IP, "DHCP", "bad ip");
    bad(MT_CFG_IP, "", "bad ip");
    bad(MT_CFG_IP, "192.168.125", "bad ip");
    bad(MT_CFG_IP, "example.com", "bad ip");

    ok(MT_CFG_NETMASK, "255.255.255.0");
    ok(MT_CFG_NETMASK, "255.255.0.0");
    ok(MT_CFG_NETMASK, "255.255.255.255");
    ok(MT_CFG_NETMASK, "128.0.0.0");
    ok(MT_CFG_NETMASK, "255.255.255.252");
    bad(MT_CFG_NETMASK, "0.0.0.0", "bad netmask");
    bad(MT_CFG_NETMASK, "255.0.255.0", "bad netmask");
    bad(MT_CFG_NETMASK, "255.255.255.1", "bad netmask");
    bad(MT_CFG_NETMASK, "24", "bad netmask");
    bad(MT_CFG_NETMASK, "", "bad netmask");

    ok(MT_CFG_GATEWAY, "192.168.125.1");
    bad(MT_CFG_GATEWAY, "", "bad gateway");
    bad(MT_CFG_GATEWAY, "dhcp", "bad gateway");

    ok(MT_CFG_DNS, "192.168.125.9");
    ok(MT_CFG_DNS, "");
    bad(MT_CFG_DNS, "dns.local", "bad dns");

    bad(MT_CFG_COUNT, "x", "unknown key");
}

static void test_split(void)
{
    char a1[] = "wifi_ssid My Net";
    char *k = NULL, *v = NULL;
    CHECK(mt_cfg_split_set(a1, &k, &v));
    CHECK_EQ_STR(k, "wifi_ssid");
    CHECK_EQ_STR(v, "My Net");

    char a2[] = "wifi_ssid  lead";  /* one separator: the value keeps a space */
    CHECK(mt_cfg_split_set(a2, &k, &v));
    CHECK_EQ_STR(k, "wifi_ssid");
    CHECK_EQ_STR(v, " lead");

    char a3[] = "dns";
    CHECK(mt_cfg_split_set(a3, &k, &v));
    CHECK_EQ_STR(k, "dns");
    CHECK_EQ_STR(v, "");

    char a4[] = "dns ";
    CHECK(mt_cfg_split_set(a4, &k, &v));
    CHECK_EQ_STR(k, "dns");
    CHECK_EQ_STR(v, "");

    char a5[] = "  ip\t192.168.1.2";
    CHECK(mt_cfg_split_set(a5, &k, &v));
    CHECK_EQ_STR(k, "ip");
    CHECK_EQ_STR(v, "192.168.1.2");

    char a6[] = "   ";
    CHECK(!mt_cfg_split_set(a6, &k, &v));
    char a7[] = "";
    CHECK(!mt_cfg_split_set(a7, &k, &v));
}

static void test_json(void)
{
    char out[1024];
    CHECK(mt_cfg_keys_json(0, out, sizeof(out)) == 2);
    CHECK_EQ_STR(out, "[]");
    mt_cfg_keys_json((1u << MT_CFG_IP) | (1u << MT_CFG_WIFI_PASSWORD), out, sizeof(out));
    CHECK_EQ_STR(out, "[\"wifi_password\",\"ip\"]");

    mt_cfg_values_t build = { { "HoneyPot", "secret12", "192.168.125.20",
                                "255.255.255.0", "192.168.125.1", "192.168.125.9" } };
    mt_cfg_values_t eff = build;
    eff.v[MT_CFG_IP] = "192.168.125.30";
    size_t n = mt_cfg_get_json(&eff, &build, 1u << MT_CFG_IP, true, out, sizeof(out));
    CHECK(n == strlen(out));
    CHECK_EQ_STR(out,
        "{\"config\":{\"wifi_ssid\":\"HoneyPot\",\"ip\":\"192.168.125.30\","
        "\"netmask\":\"255.255.255.0\",\"gateway\":\"192.168.125.1\","
        "\"dns\":\"192.168.125.9\"},"
        "\"build\":{\"wifi_ssid\":\"HoneyPot\",\"ip\":\"192.168.125.20\","
        "\"netmask\":\"255.255.255.0\",\"gateway\":\"192.168.125.1\","
        "\"dns\":\"192.168.125.9\"},"
        "\"board\":[\"ip\"],\"password_set\":true,\"pending_reboot\":true}");
    CHECK(strstr(out, "secret12") == NULL);

    /* Escaping, empty password, NULL values. */
    mt_cfg_values_t odd = { { "a\"b\\c", "", "dhcp", NULL, NULL, "" } };
    mt_cfg_get_json(&odd, &odd, 0, false, out, sizeof(out));
    CHECK(strstr(out, "\"wifi_ssid\":\"a\\\"b\\\\c\"") != NULL);
    CHECK(strstr(out, "\"netmask\":\"\"") != NULL);
    CHECK(strstr(out, "\"password_set\":false,\"pending_reboot\":false}") != NULL);

    /* Worst case fits the reply buffer budget (MT_OUT_MAX - 32 in mt_control). */
    mt_cfg_values_t big = { { "\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"",
                              "x", "255.255.255.255", "255.255.255.255",
                              "255.255.255.255", "255.255.255.255" } };
    n = mt_cfg_get_json(&big, &big, 0x3f, true, out, 1024 - 32);
    CHECK(n > 0);

    /* Too small: 0 and an empty string. */
    CHECK(mt_cfg_get_json(&build, &build, 0, false, out, 20) == 0);
    CHECK(out[0] == '\0');
}

int main(void)
{
    test_keys();
    test_ip4();
    test_validate();
    test_split();
    test_json();
    printf("%s: %d checks, %d failures\n",
           s_failures ? "FAILED" : "OK", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
