/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GVM_TRANSPORT_H
#define GVM_TRANSPORT_H
#include "shm.h"
/* Selected once by -gvm-transport tcp|rdma|shm, shared by all GVM channels. */
/* Framed backend: TCP sockets or shared-memory queues. */
extern bool gvm_transport_tcp;
extern bool gvm_tsc_active;
void gvm_irq_start(unsigned node);
int gvm_arm_counter_init(unsigned node);
int gvm_riscv_counter_init(unsigned node);
extern bool gvm_notify_capable;
extern bool gvm_notify_active;
void gvm_notify_start(unsigned node);
void gvm_tsc_start(unsigned node, int guest_khz);
void gvm_transport_close(int fd);
void gvm_transport_shutdown(int fd);
/* Set only for explicit cluster shutdown/exit, never on a network error. */
extern bool gvm_transport_stopping;
const char *gvm_transport_method(void);
int gvm_tcp_listen(const char *host, int port);
int gvm_tcp_connect(const char *host, int port);
int gvm_tcp_connect_from(const char *source, const char *host, int port);
int gvm_tcp_accept(int listener);
int gvm_tcp_send_frame(int fd, const void *data, size_t length, unsigned timeout);
int gvm_tcp_recv_frame(int fd, void *data, size_t capacity, unsigned timeout);
#endif
