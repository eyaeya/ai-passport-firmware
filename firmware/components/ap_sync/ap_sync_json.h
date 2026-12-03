#pragma once
#include "cJSON.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
cJSON *ap_sync_json_parse(const char *text, size_t length);
bool ap_sync_keys(cJSON *j, const char *const *keys, size_t count);
bool ap_sync_number(cJSON *j,const char *key,double minimum,double maximum,double *out);
bool ap_sync_hex(const char *text,size_t length);
const char *ap_sync_hex_member(cJSON *j,const char *key,size_t length);
bool ap_sync_request_id(const char *text);
/* Distinct APH2 signature and legacy cloud-proof fields; never dual-decode. */
bool ap_sync_signed_command(cJSON *j,bool honor,char payload[151],char tag[129]);
/* 512 byte limit includes newline. An ATT write contains at most one message. */
int ap_sync_control_append(char *buffer,size_t *used,const void *data,size_t length,
                           uint64_t now_ms,uint64_t *last_ms);
