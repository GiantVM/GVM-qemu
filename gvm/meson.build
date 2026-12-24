if gvm
  system_ss.add(files('topology.c', 'transport/tcp.c',
                      'transport/transport.c', 'transport/shm.c', 'transport/rpc.c',
                      'router.c', 'device/rpc.c', 'device/io.c',
                      'control/lifecycle.c'))
  if rdma.found()
    system_ss.add(files('transport/rdma.c'), rdma)
    specific_ss.add(rdma)
  endif
  specific_ss.add(files('core.c', 'cpu.c', 'device/dma.c', 'gvm-irq.c'))
  specific_ss.add(when: ['TARGET_AARCH64', 'CONFIG_KVM'],
                  if_true: files('clock/sync.c', 'clock/counter.c',
                                 '../target/arm/gvm/timer.c'))
  specific_ss.add(when: ['TARGET_RISCV64', 'CONFIG_KVM'],
                  if_true: files('clock/sync.c', 'clock/counter.c',
                                 '../target/riscv/gvm/timer.c'))
  specific_ss.add(when: 'CONFIG_I386', if_true: files('clock/sync.c', '../target/i386/gvm/gvm-tsc.c',
                                                        '../target/i386/gvm/legacy.c'))
else
  system_ss.add(files('router-stub.c'))
  specific_ss.add(when: 'CONFIG_I386', if_true: files('../target/i386/gvm/legacy-stub.c'))
endif
