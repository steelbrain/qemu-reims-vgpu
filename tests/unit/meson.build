
testblock = declare_dependency(dependencies: [block], sources: 'iothread.c')

tests = {
  'check-block-qdict': [],
  'check-qdict': [],
  'check-qnum': [],
  'check-qstring': [],
  'check-qlist': [],
  'check-qnull': [],
  'check-qobject': [],
  'check-qjson': [],
  'check-json-parser': [],
  'check-qlit': [],
  'test-error-report': [],
  'test-qobject-output-visitor': [testqapi],
  'test-clone-visitor': [testqapi],
  'test-qobject-input-visitor': [testqapi],
  'test-forward-visitor': [testqapi],
  'test-string-input-visitor': [testqapi],
  'test-string-output-visitor': [testqapi],
  'test-visitor-serialization': [testqapi],
  'test-bitmap': [],
  'test-resv-mem': [],
  # all code tested by test-x86-topo is inside topology.h
  'test-x86-topo': [],
  'test-cutils': [],
  # all code tested by test-dsound-ring is inside audio/dsound-ring.h and
  # audio/trim.h
  'test-dsound-ring': [],
  # all code tested by test-coreaudio-voice is inside audio/coreaudio-voice.h,
  # audio/start-reserve.h and audio/trim.h
  'test-coreaudio-voice': [],
  # all code tested by test-start-reserve is inside audio/start-reserve.h
  'test-start-reserve': [],
  # all code tested by test-read-ahead-pace is inside
  # hw/block/read-ahead-pace.h
  'test-read-ahead-pace': [],
  # all code tested by test-rootstock-ahead is inside
  # accel/rootstock/ahead-room.h and ahead-pace.h
  'test-rootstock-ahead': [],
  # and by test-rootstock-around inside accel/rootstock/read-around.h
  'test-rootstock-around': [],
  # and by test-rootstock-pages inside accel/rootstock/next-block.h
  'test-rootstock-pages': [],
  # and by test-rootstock-lines inside accel/rootstock/lines.h
  'test-rootstock-lines': [],
  # and by test-rootstock-timer inside accel/rootstock/which-timer.h
  'test-rootstock-timer': [],
  # all code tested by test-audio-trim is inside audio/trim.h and
  # audio/start-reserve.h
  'test-audio-trim': [],
  # all code tested by test-virtio-snd-pace is inside
  # hw/audio/virtio-snd-pace.h
  'test-virtio-snd-pace': [],
  # all code tested by test-slirp-hold is inside net/slirp-hold.h
  'test-slirp-hold': [],
  # all code tested by test-reims-pointer is inside hw/display/reims-pointer.h
  'test-reims-pointer': [],
  # all code tested by test-reims-keys is inside hw/display/reims-keys.h
  'test-reims-keys': [],
  # all code tested by test-reims-ram-prefault is inside
  # hw/display/reims-ram-prefault.h
  'test-reims-ram-prefault': [],
  # all code tested by test-reims-pool-asks is inside
  # hw/display/reims-pool-asks.h
  'test-reims-pool-asks': [],
  # all code tested by test-whpx-mmio is inside target/i386/whpx/whpx-mmio.h
  'test-whpx-mmio': [],
  # all code tested by test-first-touch is inside system/first-touch.h
  'test-first-touch': [],
  # all code tested by test-whpx-dirty is inside system/whpx-dirty.h
  'test-whpx-dirty': [],
  # all code tested by test-arm-gtimer is inside target/arm/gtimer-count.h
  'test-arm-gtimer': [],
  'test-div128': [],
  'test-shift128': [],
  'test-mul64': [],
  # all code tested by test-int128 is inside int128.h
  'test-int128': [],
  'rcutorture': [],
  'test-rcu-list': [],
  'test-rcu-simpleq': [],
  'test-rcu-tailq': [],
  'test-rcu-slist': [],
  'test-qdist': [],
  'test-qht': [],
  'test-qtree': [],
  'test-bitops': [],
  'test-bitcnt': [],
  'test-qgraph': ['../qtest/libqos/qgraph.c'],
  'check-qom-interface': [qom],
  'check-qom-proplist': [qom],
  'test-qemu-opts': [],
  'test-keyval': [testqapi],
  'test-logging': [],
  'test-qapi-util': [],
  'test-interval-tree': [],
  'test-fifo': [],
  'test-envlist': [],
}

# all code tested by test-prealloc-collapse is Linux's, in util/oslib-posix.c
if host_os == 'linux'
  tests += {'test-prealloc-collapse': []}
endif

# all code tested by test-rootstock-whole is inside accel/rootstock/whole.c
if host_os == 'linux' and cpu == 'x86_64'
  tests += {'test-rootstock-whole': []}
endif

# all code tested by test-rootstock-store-windows is inside
# accel/rootstock/store-windows.c
if host_os == 'windows' and cpu == 'x86_64'
  tests += {'test-rootstock-store-windows': []}
endif

# util/qemu-thread-posix.c asks for a stack size on macOS alone
if host_os == 'darwin'
  tests += {'test-thread-stack': []}
endif

# util/qemu-timer.c waits with poll() rather than GLib's g_poll() on macOS
if host_os == 'darwin'
  tests += {'test-poll-darwin': []}
endif

if have_system or have_tools
  tests += {
    'test-qmp-event': [testqapi],
    'test-vcpu-gate': ['../../accel/vcpu-gate.c'],
  }

  if seccomp.found()
    tests += {'test-seccomp': ['../../system/qemu-seccomp.c', seccomp]}
  endif
endif

if have_block
  tests += {
    'test-coroutine': [testblock],
    'test-aio': [testblock],
    'test-aio-multithread': [testblock],
    'test-throttle': [testblock],
    'test-thread-pool': [testblock],
    'test-hbitmap': [testblock],
    'test-bdrv-drain': [testblock],
    'test-bdrv-graph-mod': [testblock],
    'test-blockjob': [testblock],
    'test-blockjob-txn': [testblock],
    'test-block-backend': [testblock],
    'test-block-accounting': [testblock],
    'test-block-iothread': [testblock],
    'test-qcow2-compressed': [testblock],
    'test-write-out': [testblock],
    'test-write-threshold': [testblock],
    'test-crypto-hash': [crypto],
    'test-crypto-hmac': [crypto],
    'test-crypto-cipher': [crypto],
    'test-crypto-akcipher': [crypto],
    'test-crypto-secret': [crypto, keyutils],
    'test-crypto-der': [crypto],
    'test-authz-simple': [authz],
    'test-authz-list': [authz],
    'test-authz-listfile': [authz],
    'test-io-task': [testblock],
    'test-io-channel-socket': ['socket-helpers.c', 'io-channel-helpers.c', io],
    'test-io-channel-file': ['io-channel-helpers.c', io],
    'test-io-channel-command': ['io-channel-helpers.c', io],
    'test-io-channel-buffer': ['io-channel-helpers.c', io],
    'test-io-channel-null': [io],
    'test-crypto-ivgen': [io],
    'test-crypto-afsplit': [io],
    'test-crypto-block': [io],
    'test-timed-average': [],
    'test-uuid': [],
  }
  if gnutls.found() and \
     tasn1.found() and \
     host_os != 'windows'
    tests += {
      'test-crypto-tlscredsx509': ['crypto-tls-x509-helpers.c',
                                   tasn1, crypto, gnutls],
      'test-crypto-tlssession': ['crypto-tls-x509-helpers.c', 'crypto-tls-psk-helpers.c',
                                 tasn1, crypto, gnutls],
      'test-io-channel-tls': ['io-channel-helpers.c', 'crypto-tls-x509-helpers.c',
                              tasn1, io, crypto, gnutls]}
  endif
  if pam.found()
    tests += {'test-authz-pam': [authz]}
  endif
  # block/file-win32.c builds on Windows alone
  if host_os == 'windows'
    tests += {'test-file-win32': [testblock]}
    tests += {'test-oslib-win32': []}
  endif
  # block/file-posix.c's flush asks a Mac's drive for a barrier
  if host_os == 'darwin'
    tests += {'test-barrier-fsync': []}
  endif
  # it overrides the C library's calls, which only a dynamic libc lets it
  if host_os == 'linux' and not get_option('prefer_static')
    tests += {'test-discard': [testblock]}
    tests += {'test-file-quota': [testblock]}
  endif
  if host_os != 'windows'
    tests += {
      'test-io-channel-websock': [io],
      'test-image-locking': [testblock],
      'test-nested-aio-poll': [],
    }
  endif
  if config_host_data.get('CONFIG_REPLICATION')
    tests += {'test-replication': [testblock]}
  endif
  tests += {'test-crypto-pbkdf': [io]}
endif

if have_system
  tests += {
    'ptimer-test': ['ptimer-test-stubs.c', meson.project_source_root() / 'hw/core/ptimer.c'],
    'test-iov': [],
    'test-opts-visitor': [testqapi],
    'test-xs-node': [qom],
    'test-virtio-dmabuf': [meson.project_source_root() / 'hw/display/virtio-dmabuf.c'],
    'test-audio-rate': [meson.project_source_root() / 'audio/mixeng.c', genh, libm],
    'test-qmp-cmds': [testqapi],
    'test-xbzrle': [migration],
    'test-util-sockets': ['socket-helpers.c'],
    'test-base64': [],
    'test-bufferiszero': [],
    'test-smp-parse': [qom, meson.project_source_root() / 'hw/core/machine-smp.c'],
    'test-vmstate': [migration, io],
    'test-hid-keyboard': [migration, io, pixman,
                          meson.project_source_root() / 'hw/input/hid.c',
                          meson.project_source_root() / 'ui/input-keymap.c'],
    'test-cpr': [migration, io, meson.project_source_root() / 'migration/cpr.c'],
    'test-yank': ['socket-helpers.c', qom, io, chardev],
    'test-ram-discard-manager': [
      'test-ram-discard-manager.c',
      'test-ram-discard-manager-stubs.c',
      meson.project_source_root() / 'system/ram-discard-manager.c',
      genh, qemuutil, qom
    ],
  }
  if config_host_data.get('CONFIG_INOTIFY1')
    tests += {'test-util-filemonitor': []}
  endif
  if pulse.found()
    tests += {'test-audio-volume': [pulse, libm]}
  endif
  if vnc.found() and pixman.found() and host_os != 'windows'
    vnc_test_ss = vnc_ss.apply({}, strict: false)
    tests += {'test-vnc-display': ['test-vnc-display-stubs.c',
                                   vnc_test_ss.sources(),
                                   vnc_test_ss.dependencies(),
                                   qom, io, crypto, ui]}
  endif
  # The backends' voices, each against a server of its test's own, which stands
  # in for the client library's calls: where the backends are linked in, and
  # the client libraries are shared ones.
  if host_os == 'linux' and not enable_modules and \
     not get_option('prefer_static')
    test_audio = [meson.project_source_root() / 'tests/audio/audio-stubs.c',
                  dbus_display1, audio, gio, spice, sdl]
    if pulse.found()
      tests += {'test-paaudio': [test_audio, pulse]}
    endif
    if pipewire.found()
      tests += {'test-pwaudio': [test_audio, pipewire]}
    endif
    if alsa.found()
      tests += {'test-audio-silent': [test_audio]}
    endif
  endif

  # Some tests: test-char, test-qdev-global-props, and test-qga,
  # are not runnable under TSan due to a known issue.
  # https://github.com/google/sanitizers/issues/1116
  if not get_option('tsan')
    if host_os != 'windows'
        tests += {
          'test-char': ['socket-helpers.c', qom, io, chardev]
        }
    endif

    tests += {
      'test-qdev-global-props': [qom, hwcore]
    }
  endif
  tests += {'test-qdev': [qom, hwcore]}
endif

if have_ga and host_os in ['freebsd', 'linux']
  tests += {'test-qga': ['../qtest/libqmp.c', '../qtest/libqtest.c']}
  test_deps += {'test-qga': qga}
endif

test_env = environment()
test_env.set('G_TEST_SRCDIR', meson.current_source_dir())
test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

slow_tests = {
  'test-aio-multithread' : 120,
  'test-bufferiszero': 60,
  'test-crypto-block' : 300,
  'test-crypto-tlscredsx509': 90,
  'test-crypto-tlssession': 90,
  'test-replication': 60,
  'rcutorture': 30,
  'test-rcu-list': 30,
  'test-rcu-simpleq': 30,
  'test-rcu-tailq': 30,
  'test-rcu-slist': 30,
  'test-thread-pool': 30,
}

foreach test_name, extra: tests
  src = [test_name + '.c']
  deps = [qemuutil]
  if extra.length() > 0
    # use a sourceset to quickly separate sources and deps
    test_ss = ss.source_set()
    test_ss.add(extra)
    src += test_ss.all_sources()
    deps += test_ss.all_dependencies()
  endif
  exe = executable(test_name, src, genh, dependencies: deps)

  test(test_name, exe,
       depends: test_deps.get(test_name, []),
       env: test_env,
       args: ['--tap', '-k'],
       protocol: 'tap',
       timeout: slow_tests.get(test_name, 30),
       priority: slow_tests.get(test_name, 30),
       suite: ['unit'] +
              (slow_tests.has_key(test_name) ? ['slow'] : []))
endforeach

# Multi targets test
if multi_target_objects != []
  test('test-multi-target',
       executable('test-multi-target',
                  sources: [multi_target_crates, files('test-multi-target.c')],
                  dependencies: multi_target_deps,
                  objects: multi_target_objects,
                  link_depends: [block_syms, qemu_syms],
                  link_args: multi_target_link_args),
       suite: ['unit'])
endif
