specific_ss.add(when: 'CONFIG_ROOTSTOCK', if_true: files(
  'guest-cpus.c',
  'host.c',
  'log-later.c',
  'whole.c',
))
if host_os == 'windows'
  specific_ss.add(when: 'CONFIG_ROOTSTOCK', if_true: files(
    'rootstock-windows.c',
    'store-windows.c',
  ))
else
  specific_ss.add(when: 'CONFIG_ROOTSTOCK', if_true: files(
    'rootstock-all.c',
  ))
endif
