#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_WOL_MAGIC_PACKET_LEN 102
#define TR_WOL_PORT             9

typedef struct {
    char name[32];
    char mac[18];
    char ip[16];
    char broadcast[16];
    char subnet[20];
} tr_lan_iface_t;

bool tr_wol_parse_mac(const char *raw, uint8_t out[6]);
bool tr_wol_normalize_mac(const char *raw, char out[18]);
bool tr_wol_build_magic_packet(const char *mac_str, uint8_t out[TR_WOL_MAGIC_PACKET_LEN]);

bool tr_wol_parse_ipv4(const char *ip, uint32_t *out_host_order);
void tr_wol_format_ipv4(uint32_t ip_host_order, char out[16]);
bool tr_wol_compute_subnet(uint32_t ip, uint32_t mask,
                           uint32_t *out_network, uint32_t *out_broadcast,
                           int *out_prefix, char cidr_out[20]);

bool tr_wol_is_valid_broadcast_ipv4(const char *ip);
bool tr_wol_is_allowed_local_broadcast(const char *ip,
                                       const tr_lan_iface_t *lans, size_t lan_count);

size_t tr_wol_active_lan_interfaces(tr_lan_iface_t *out, size_t cap);

int tr_wol_validate_request(bool is_direct, bool is_local,
                            const char *body_json, size_t body_len,
                            const tr_lan_iface_t *local_lans, size_t local_lan_count,
                            char out_mac[18], char out_broadcast[16],
                            char *err_buf, size_t err_cap, int *http_status_out);

int tr_wol_send_magic_packet(const char *mac, const char *broadcast,
                             const tr_lan_iface_t *local_lans, size_t local_lan_count,
                             char *err_buf, size_t err_cap, int *http_status_out);

#ifdef __cplusplus
}
#endif
