if gvm
  system_ss.add(files('topology.c', 'gvm-transport.c', 'gvm-shm.c', 'rdma-gvm.c',
                      'interrupt-router.c'), rdma)
  specific_ss.add(files('core.c', 'cpu.c', 'dma.c', 'gvm-private-io.c', 'gvm-irq.c'), rdma)
  specific_ss.add(when: ['TARGET_AARCH64', 'CONFIG_KVM'],
                  if_true: files('clock/sync.c', '../target/arm/gvm/timer.c'))
  specific_ss.add(when: 'CONFIG_I386', if_true: files('clock/sync.c', '../target/i386/gvm/gvm-tsc.c'))
else
  system_ss.add(files('interrupt-router-stub.c'))
endif
