// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct data_family {
    int sock;
    uint32_t node;
    uint32_t port;
    uint32_t handle;
    char address[64];
    char gateway[48];
    char dns[2][48];
    int mtu;
};

struct data_call {
    bool active;
    int channel;
    struct data_family v4;
    struct data_family v6;
};

struct data_request {
    const char *apn;
    const char *user;
    const char *password;
    int auth;
    bool ipv4;
    bool ipv6;
};

void data_call_init(struct data_call *call, int channel);
int data_call_start(struct data_call *call, const struct data_request *req, int *end_reason);
void data_call_stop(struct data_call *call);
bool data_call_poll(struct data_call *call);

#ifdef __cplusplus
}
#endif
