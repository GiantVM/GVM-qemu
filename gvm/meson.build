if gvm
  system_ss.add(files('topology.c', 'transport/tcp.c', 'transport/rdma.c',
                      'transport/transport.c', 'transport/shm.c', 'transport/rpc.c',
                      'router.c', 'device/rpc.c', 'device/io.c',
                      'legacy-x86.c', 'control/lifecycle.c'), rdma)
  specific_ss.add(files('core.c', 'cpu.c', 'device/dma.c', 'device/private-io.c', 'gvm-irq.c'), rdma)
  specific_ss.add(when: ['TARGET_AARCH64', 'CONFIG_KVM'],
                  if_true: files('clock/sync.c', '../target/arm/gvm/timer.c'))
  specific_ss.add(when: 'CONFIG_I386', if_true: files('clock/sync.c', '../target/i386/gvm/gvm-tsc.c'))
else
  system_ss.add(files('router-stub.c'))
endif
