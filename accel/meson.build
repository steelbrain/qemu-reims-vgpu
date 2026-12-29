common_ss.add(files('accel-common.c'))
system_ss.add(files('accel-system.c', 'accel-blocker.c', 'accel-qmp.c', 'accel-irq.c',
                    'vcpu-gate.c'))
user_ss.add(files('accel-user.c'))

subdir('tcg')
if have_system
  subdir('hvf')
  subdir('whpx')
  subdir('qtest')
  subdir('kvm')
  subdir('xen')
  subdir('stubs')
  subdir('mshv')
  subdir('nitro')
  subdir('rootstock')
endif

# qtest
system_ss.add(files('dummy-cpus.c'))
