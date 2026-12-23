vfio_ss = ss.source_set()
if gvm
  vfio_ss.add(files(
    'ddev-dma.c',
    'ddev-physical.c',
    'ddev-iavf.c',
    'ddev-iavf-admin.c',
    'ddev-iavf-bar.c',
  ))
  vfio_ss.add(when: 'CONFIG_VFIO_PCI', if_true: files('ddev-dma-bridge.c'))
else
  vfio_ss.add(files('ddev-stub.c'))
endif
vfio_ss.add(files(
  'helpers.c',
  'common.c',
  'container-base.c',
  'container.c',
  'migration.c',
  'cpr.c',
))
vfio_ss.add(when: 'CONFIG_PSERIES', if_true: files('spapr.c'))
vfio_ss.add(when: 'CONFIG_IOMMUFD', if_true: files(
  'iommufd.c',
))
vfio_ss.add(when: 'CONFIG_VFIO_PCI', if_true: files(
  'display.c',
  'pci-quirks.c',
  'pci.c',
))
vfio_ss.add(when: 'CONFIG_VFIO_CCW', if_true: files('ccw.c'))
vfio_ss.add(when: 'CONFIG_VFIO_PLATFORM', if_true: files('platform.c'))
vfio_ss.add(when: 'CONFIG_VFIO_XGMAC', if_true: files('calxeda-xgmac.c'))
vfio_ss.add(when: 'CONFIG_VFIO_AMD_XGBE', if_true: files('amd-xgbe.c'))
vfio_ss.add(when: 'CONFIG_VFIO_AP', if_true: files('ap.c'))
vfio_ss.add(when: 'CONFIG_VFIO_IGD', if_true: files('igd.c'))

specific_ss.add_all(when: 'CONFIG_VFIO', if_true: vfio_ss)
