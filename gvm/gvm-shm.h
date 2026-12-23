/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GVM_SHM_H
#define GVM_SHM_H
extern bool gvm_transport_shm;
void gvm_shm_init(const char *path, unsigned node, unsigned nodes,
                  uint64_t ram_size, unsigned cpus, unsigned local_cpus);
int gvm_shm_session_fd(void);
void *gvm_shm_map_ram(const char *name, uint64_t size);
int gvm_shm_listen(int channel);
int gvm_shm_connect(int channel);
int gvm_shm_accept(int handle);
int gvm_shm_wait(int handle, unsigned timeout);
int gvm_shm_send(int handle, const void *data, size_t size, unsigned timeout);
int gvm_shm_recv(int handle, void *data, size_t capacity, unsigned timeout);
void gvm_shm_shutdown(int handle);
#endif
