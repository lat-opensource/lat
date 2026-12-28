linux_user_ss.add(files(
  'elfload-pagesize.c',
  'elfload.c',
  'exit.c',
  'fd-trans.c',
  'guest-fd-table.c',
  'guest-seccomp.c',
  'linuxload.c',
  'main.c',
  'latc-bundle-loader.c',
  'guest-elf-map.c',
  'guest-pe-map.c',
  'pe-image.c',
  'latcd-client.c',
  'auto-config.c',
  'latcd-protocol.c',
  'tb-key-set.c',
  'translation-config.c',
  'key-journal.c',
  'mmap.c',
  'safe-syscall.S',
  'signal.c',
  'strace.c',
  'syscall.c',
  'uaccess.c',
  'uname.c',
  'vm86.c',
  'steam.c'
))
linux_user_ss.add(rt)
linux_user_ss.add(lat_file_digest_dep)
linux_user_ss.add(when: 'TARGET_X86_64',
                  if_true: files('latc-aot-v2-runner.c'),
                  if_false: files('latc-aot-v2-runner-stub.c'))

if 'CONFIG_LATX' in config_host
  linux_user_ss.add(lat_aot_runtime_dep, libdl)
  linux_user_ss.add(files('../tools/latc/aot-v2/common/single-current.c',
                          '../tools/latc/aot-v2/compiler/module-inspect.c',
                          '../tools/latc/aot-v2/runtime/elf-validate.c',
                          '../tools/latc/native/format/native-image.c'))
  linux_user_ss.add(when: 'TARGET_X86_64',
                    if_true: files('../tools/latc/latcd/journal-store.c'))
  linux_user_ss.add(declare_dependency(include_directories: include_directories(
    '../tools/latc/aot-v2/include', '../tools/latc/aot-v2/compiler',
    '../tools/latc/aot-v2/runtime', '../tools/latc/latcd',
    '../tools/latc/native/format')))
endif

if 'CONFIG_LATX' in config_host
  linux_user_ss.add(lat_aot_runtime_dep)
endif

linux_user_ss.add(when: 'TARGET_HAS_BFLT', if_true: files('flatload.c'))
linux_user_ss.add(when: 'CONFIG_ARM_COMPATIBLE_SEMIHOSTING', if_true: files('semihost.c'))

syscall_nr_generators = {}

gen_vdso_exe = executable('gen-vdso', 'gen-vdso.c',
                          native: true, build_by_default: false)
gen_vdso = generator(gen_vdso_exe, output: '@BASENAME@.c.inc',
                     arguments: ['-o', '@OUTPUT@', '@EXTRA_ARGS@', '@INPUT@'])

subdir('i386')
subdir('x86_64')
