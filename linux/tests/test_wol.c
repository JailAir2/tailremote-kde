#include "tr_wol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static void test_mac_parsing(void) {
    uint8_t raw[6];
    char norm[18];

    CHECK(tr_wol_parse_mac("aa:bb:cc:dd:ee:ff", raw));
    CHECK(raw[0] == 0xAA && raw[1] == 0xBB && raw[2] == 0xCC &&
          raw[3] == 0xDD && raw[4] == 0xEE && raw[5] == 0xFF);

    CHECK(tr_wol_normalize_mac("0a:1b:2c:3d:4e:5f", norm));
    CHECK(strcmp(norm, "0A:1B:2C:3D:4E:5F") == 0);

    CHECK(!tr_wol_parse_mac("", raw));
    CHECK(!tr_wol_parse_mac("AA-BB-CC-DD-EE-FF", raw));
    CHECK(!tr_wol_parse_mac("AA:BB:CC:DD:EE", raw));
    CHECK(!tr_wol_parse_mac("AA:BB:CC:DD:EE:FF:00", raw));
    CHECK(!tr_wol_parse_mac("GG:BB:CC:DD:EE:FF", raw));
    CHECK(!tr_wol_parse_mac("00:00:00:00:00:00", raw));
    CHECK(!tr_wol_parse_mac("FF:FF:FF:FF:FF:FF", raw));
    CHECK(!tr_wol_parse_mac("ff:ff:ff:ff:ff:ff", raw));
}

static void test_magic_packet(void) {
    uint8_t pkt[TR_WOL_MAGIC_PACKET_LEN];
    const uint8_t expected_mac[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};

    CHECK(sizeof(pkt) == 102);
    CHECK(tr_wol_build_magic_packet("12:34:56:78:9a:bc", pkt));

    for (int i = 0; i < 6; ++i) {
        CHECK(pkt[i] == 0xFF);
    }
    for (int rep = 0; rep < 16; ++rep) {
        CHECK(memcmp(pkt + 6 + rep * 6, expected_mac, 6) == 0);
    }

    CHECK(!tr_wol_build_magic_packet("00:00:00:00:00:00", pkt));
    CHECK(!tr_wol_build_magic_packet("invalid", pkt));
}

static void test_subnet_and_broadcast(void) {
    uint32_t ip = 0, mask = 0, net = 0, bcast = 0;
    int prefix = 0;
    char cidr[20];
    char bcast_str[16];

    CHECK(tr_wol_parse_ipv4("192.168.3.11", &ip));
    CHECK(tr_wol_parse_ipv4("255.255.255.0", &mask));
    CHECK(tr_wol_compute_subnet(ip, mask, &net, &bcast, &prefix, cidr));
    CHECK(prefix == 24);
    CHECK(strcmp(cidr, "192.168.3.0/24") == 0);
    tr_wol_format_ipv4(bcast, bcast_str);
    CHECK(strcmp(bcast_str, "192.168.3.255") == 0);

    CHECK(tr_wol_parse_ipv4("10.20.5.77", &ip));
    CHECK(tr_wol_parse_ipv4("255.255.252.0", &mask));
    CHECK(tr_wol_compute_subnet(ip, mask, &net, &bcast, &prefix, cidr));
    CHECK(prefix == 22);
    CHECK(strcmp(cidr, "10.20.4.0/22") == 0);
    tr_wol_format_ipv4(bcast, bcast_str);
    CHECK(strcmp(bcast_str, "10.20.7.255") == 0);

    CHECK(!tr_wol_compute_subnet(ip, 0x00000000u, NULL, NULL, NULL, NULL));
    CHECK(!tr_wol_compute_subnet(ip, 0xFFFFFFFEu, NULL, NULL, NULL, NULL));
    CHECK(!tr_wol_compute_subnet(ip, 0xFFFFFFFFu, NULL, NULL, NULL, NULL));
    CHECK(!tr_wol_compute_subnet(ip, 0xFF00FF00u, NULL, NULL, NULL, NULL));

    CHECK(!tr_wol_parse_ipv4("01.2.3.4", &ip));
    CHECK(!tr_wol_is_valid_broadcast_ipv4("0.0.0.0"));
    CHECK(!tr_wol_is_valid_broadcast_ipv4("127.0.0.1"));
    CHECK(!tr_wol_is_valid_broadcast_ipv4("127.255.255.255"));
    CHECK(tr_wol_is_valid_broadcast_ipv4("255.255.255.255"));
    CHECK(tr_wol_is_valid_broadcast_ipv4("192.168.3.255"));

    tr_lan_iface_t lan = {
        .name = "wlp1s0",
        .mac = "AA:BB:CC:DD:EE:FF",
        .ip = "192.168.3.11",
        .broadcast = "192.168.3.255",
        .subnet = "192.168.3.0/24",
    };
    CHECK(tr_wol_is_allowed_local_broadcast("255.255.255.255", &lan, 1));
    CHECK(tr_wol_is_allowed_local_broadcast("192.168.3.255", &lan, 1));
    CHECK(!tr_wol_is_allowed_local_broadcast("192.168.4.255", &lan, 1));
    CHECK(!tr_wol_is_allowed_local_broadcast("127.0.0.1", &lan, 1));
}

static void test_request_validation(void) {
    tr_lan_iface_t lan = {
        .name = "wlp1s0",
        .mac = "AA:BB:CC:DD:EE:FF",
        .ip = "192.168.3.11",
        .broadcast = "192.168.3.255",
        .subnet = "192.168.3.0/24",
    };

    char mac[18], bcast[16], err[128];
    int status = 0;

    const char *valid_body = "{\"mac\":\"aa:bb:cc:dd:ee:01\",\"broadcast\":\"192.168.3.255\"}";
    CHECK(tr_wol_validate_request(true, false, valid_body, strlen(valid_body),
                                  &lan, 1, mac, bcast, err, sizeof(err), &status) == -1);
    CHECK(status == 403);

    CHECK(tr_wol_validate_request(false, false, valid_body, strlen(valid_body),
                                  &lan, 1, mac, bcast, err, sizeof(err), &status) == 0);
    CHECK(strcmp(mac, "AA:BB:CC:DD:EE:01") == 0);
    CHECK(strcmp(bcast, "192.168.3.255") == 0);

    const char *bad_json = "not-json";
    CHECK(tr_wol_validate_request(false, false, bad_json, strlen(bad_json),
                                  &lan, 1, mac, bcast, err, sizeof(err), &status) == -1);
    CHECK(status == 400);

    const char *bad_mac = "{\"mac\":\"00:00:00:00:00:00\"}";
    CHECK(tr_wol_validate_request(false, false, bad_mac, strlen(bad_mac),
                                  &lan, 1, mac, bcast, err, sizeof(err), &status) == -1);
    CHECK(status == 400);

    const char *bad_bcast = "{\"mac\":\"aa:bb:cc:dd:ee:01\",\"broadcast\":\"10.0.0.255\"}";
    CHECK(tr_wol_validate_request(false, false, bad_bcast, strlen(bad_bcast),
                                  &lan, 1, mac, bcast, err, sizeof(err), &status) == -1);
    CHECK(status == 400);
}

int main(void) {
    test_mac_parsing();
    test_magic_packet();
    test_subnet_and_broadcast();
    test_request_validation();
    printf("test_wol: all assertions passed\n");
    return 0;
}
