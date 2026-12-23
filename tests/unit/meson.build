test_elfload_pagesize = executable(
  'test-elfload-pagesize',
  files('test-elfload-pagesize.c'),
  '../../linux-user/elfload-pagesize.c',
  dependencies: glib,
)

test(
  'test-elfload-pagesize',
  test_elfload_pagesize,
  suite: 'lat-pr-fast',
)

test_exclusive_timeout = executable(
  'test-exclusive-timeout',
  files('test-exclusive-timeout.c'),
  '../../cpus-common.c',
  include_directories: include_directories('../..'),
  dependencies: [glib, qemuutil, qom],
)

test(
  'test-exclusive-timeout',
  test_exclusive_timeout,
  suite: 'lat-pr-fast',
)

if 'CONFIG_LATX' in config_host
  test_util_path = executable(
    'test-util-path',
    files('test-util-path.c'),
    dependencies: [glib, qemuutil],
    build_by_default: false,
  )

  test(
    'test-util-path',
    test_util_path,
    suite: 'lat-pr-fast',
  )
endif

if 'CONFIG_LATX' in config_host
  test(
    'test-callback-result',
    python,
    args: [files('test-callback-result.py'), project_source_root],
    suite: 'lat-pr-fast',
    # Compiles assertion-enabled and NDEBUG fixtures under QEMU in CI.
    timeout: 90,
  )

  test_callback_args = executable(
    'test-callback-args',
    files(
      'test-callback-args.c',
      '../../target/i386/latx/context/callback-args.c',
    ),
    include_directories: include_directories('../..'),
    build_by_default: false,
  )

  test(
    'test-callback-args',
    test_callback_args,
    suite: 'lat-pr-fast',
  )
endif

if 'CONFIG_LATX' in config_host and host_machine.cpu_family() == 'loongarch64'
  test_kzt_callback_fpr = executable(
    'test-kzt-callback-fpr',
    files(
      'test-kzt-callback-fpr.c',
      '../../target/i386/latx/context/callback-fpr.S',
    ),
    include_directories: include_directories('../..'),
    dependencies: glib,
    build_by_default: false,
  )

  test(
    'test-kzt-callback-fpr',
    test_kzt_callback_fpr,
    suite: 'lat-pr-fast',
  )
endif

test(
  'test-latx-smc-shmm',
  python,
  args: [files('test-latx-smc-shmm.py'), project_source_root],
  suite: 'lat-pr-fast',
)

test(
  'test-i386-shared-mmap-failure',
  python,
  args: [files('test-i386-shared-mmap-failure.py'), project_source_root],
  suite: 'lat-pr-fast',
)

test(
  'test-latx-smc-fallback',
  python,
  args: [files('test-latx-smc-fallback.py'), project_source_root],
  suite: 'lat-pr-fast',
)

test(
  'test-latx-jecxz-opt',
  python,
  args: [files('test-latx-jecxz-opt.py')],
  suite: 'lat-pr-fast',
)

test(
  'test-x11-synchronize-callback',
  python,
  args: [
    files('check-x11-synchronize-callback.py'),
    project_source_root / 'target/i386/latx/context/wrappedlibx11.c',
  ],
  suite: 'lat-pr-fast',
)

test(
  'test-xcb-image-wrappers',
  python,
  args: [
    files('check-xcb-image-wrappers.py'),
    project_source_root / 'target/i386/latx/include/wrappedlibxcbimage_private.h',
    project_source_root / 'target/i386/latx/include/wrapper.h',
    project_source_root / 'target/i386/latx/context/wrapper.c',
  ],
  suite: 'lat-pr-fast',
)

test(
  'test-x11-async-wrapper-routing',
  python,
  args: [
    files('check-x11-async-wrapper.py'),
    project_source_root / 'target/i386/latx/context/wrappedlibx11.c',
    project_source_root / 'target/i386/latx/include/wrappedlibx11_private.h',
    project_source_root / 'target/i386/latx/include/generated/wrappedlibx11types.h',
  ],
  suite: 'lat-pr-fast',
)

# Keep the SHBR semantic inventory and its static coverage contracts in the
# ordinary PR suite.  These scripts inspect source files only, so they must
# not require a LATX target binary or cause one to be built.
hbr_python_env = environment()
hbr_python_env.set('PYTHONPATH', project_source_root / 'scripts')

test(
  'test-latx-hbr-semantics-generated',
  python,
  args: [
    project_source_root / 'scripts/generate_latx_hbr_semantics.py',
    '--check',
  ],
  suite: 'lat-pr-fast',
)

test(
  'test-latx-hbr-audit',
  python,
  args: [project_source_root / 'scripts/test_latx_hbr_audit.py'],
  env: hbr_python_env,
  suite: 'lat-pr-fast',
)

test(
  'test-latx-hbr-metrics',
  python,
  args: [project_source_root / 'scripts/test_latx_hbr_metrics.py'],
  env: hbr_python_env,
  suite: 'lat-pr-fast',
)

test_hbr_live_transfer = executable(
  'test-latx-hbr-live-transfer',
  files('../../target/i386/latx/optimization/tests/hbr-live-transfer-test.c'),
  include_directories: include_directories('../../target/i386/latx/include'),
  build_by_default: false,
)

test(
  'test-latx-hbr-live-transfer',
  test_hbr_live_transfer,
  suite: 'lat-pr-fast',
)

test_rcu_lazy_thread = executable(
  'test-rcu-lazy-thread',
  files('test-rcu-lazy-thread.c'),
  include_directories: include_directories('../..'),
  dependencies: [glib, qemuutil],
)

test(
  'test-rcu-lazy-thread',
  test_rcu_lazy_thread,
  suite: 'lat-pr-fast',
)

if 'CONFIG_POSIX' in config_host
  test_rcu_fork_queue = executable(
    'test-rcu-fork-queue',
    files('test-rcu-fork-queue.c') + genh,
    include_directories: include_directories('../..'),
    dependencies: [glib, qemuutil],
    build_by_default: false,
  )
  # QEMU user-mode can strand post-fork worker startup after several emulated
  # tests have competed.  Run this fork/thread stress test first and isolated.
  test('test-rcu-fork-queue', test_rcu_fork_queue,
       suite: 'lat-pr-fast', timeout: 45, is_parallel: false, priority: 100)
  if 'CONFIG_LATX' in config_host and 'CONFIG_LATX_KZT' in config_host
    test('test-rcu-fork-queue-held-reader', test_rcu_fork_queue,
         args: ['--held-reader'], suite: 'lat-pr-fast', timeout: 45,
         is_parallel: false, priority: 100)
  endif
endif

if 'CONFIG_LATX' in config_host
  test_x11_async_handler = executable(
    'test-x11-async-handler',
    files('test-x11-async-handler.c'),
    include_directories: include_directories('../..'),
    dependencies: dependency('threads'),
    build_by_default: false,
  )

  test(
    'test-x11-async-handler',
    test_x11_async_handler,
    suite: 'lat-pr-fast',
  )
endif

test_kzt_path_collection = executable(
  'test-kzt-path-collection',
  files(
    'kzt/test_kzt_path_collection.c',
    '../../target/i386/latx/context/pathcoll.c',
  ) + genh,
  include_directories: include_directories('../../target/i386/latx/include'),
  dependencies: [glib],
)
test('test-kzt-path-collection', test_kzt_path_collection, suite: 'lat-pr-fast')

test(
  'test-kzt-elf-lifecycle',
  python,
  args: [files('kzt/test-kzt-elf-lifecycle.py'), project_source_root],
  suite: 'lat-pr-fast',
)

test(
  'test-kzt-callback-branch',
  python,
  args: [files('kzt/test-kzt-callback-branch.py'), project_source_root,
         '--cc', ' '.join(cc.cmd_array())],
  suite: 'lat-pr-fast',
)

test_kzt_public_loader_observer = executable(
  'test-kzt-public-loader-observer',
  files(
    'kzt/test_kzt_public_loader_observer.c',
    '../../target/i386/latx/context/kzt_public_loader_observer.c',
  ),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
)

test(
  'test-kzt-public-loader-observer',
  test_kzt_public_loader_observer,
  suite: 'lat-pr-fast',
)

test_kzt_guest_tls_policy = executable(
  'test-kzt-guest-tls-policy',
  files('kzt/test_kzt_guest_tls_policy.c'),
  include_directories: include_directories('../../target/i386/latx/include'),
  build_by_default: false,
)
test('test-kzt-guest-tls-policy', test_kzt_guest_tls_policy, suite: 'lat-pr-fast')

test_kzt_guest_tls_epoch = executable(
  'test-kzt-guest-tls-epoch',
  files('kzt/test_kzt_guest_tls_epoch.c'),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
  build_by_default: false,
)

test(
  'test-kzt-guest-tls-epoch',
  test_kzt_guest_tls_epoch,
  suite: 'lat-pr-fast',
)

test_kzt_guest_tls_rseq = executable(
  'test-kzt-guest-tls-rseq',
  files('kzt/test_kzt_guest_tls_rseq.c'),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
  build_by_default: false,
)

test(
  'test-kzt-guest-tls-rseq',
  test_kzt_guest_tls_rseq,
  suite: 'lat-pr-fast',
)

test(
  'check-kzt-rseq-registration',
  python,
  args: [
    files('kzt/check_kzt_rseq_registration.py'),
    project_source_root / 'target/i386/latx/context/kzt-guest-tls.c',
    project_source_root / 'linux-user/syscall.c',
  ],
  suite: 'lat-pr-fast',
)

test(
  'check-kzt-tls-refresh-boundary',
  python,
  args: [
    files('kzt/check_kzt_tls_refresh_boundary.py'),
    project_source_root / 'target/i386/latx/context/callback.c',
    project_source_root / 'target/i386/latx/context/wrappedlibdl.c',
    project_source_root / 'target/i386/latx/context/myalign.c',
  ],
  suite: 'lat-pr-fast',
)

test(
  'check-kzt-tls-preinit-deferral',
  python,
  args: [
    files('kzt/check_kzt_tls_preinit_deferral.py'),
    project_source_root / 'target/i386/latx/context/myalign.c',
    project_source_root / 'target/i386/latx/context/kzt-guest-tls.c',
  ],
  suite: 'lat-pr-fast',
)

test_kzt_guest_tls_preinit_policy = executable(
  'test-kzt-guest-tls-preinit-policy',
  files('kzt/test_kzt_guest_tls_preinit_policy.c'),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
  build_by_default: false,
)

test(
  'test-kzt-guest-tls-preinit-policy',
  test_kzt_guest_tls_preinit_policy,
  suite: 'lat-pr-fast',
)

test_kzt_relocation_transaction = executable(
  'test-kzt-relocation-transaction',
  files(
    'kzt/test_kzt_relocation_transaction.c',
    '../../target/i386/latx/context/kzt_relocation_transaction.c',
  ),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
)

test(
  'test-kzt-relocation-transaction',
  test_kzt_relocation_transaction,
  suite: 'lat-pr-fast',
)

test_kzt_address_policy = executable(
  'test-kzt-address-policy',
  files('kzt/test_kzt_address_policy.c'),
  include_directories: include_directories(
    '../../target/i386/latx/include',
  ),
  build_by_default: false,
)

test(
  'test-kzt-address-policy',
  test_kzt_address_policy,
  suite: 'lat-pr-fast',
)

if 'CONFIG_LATX_CAPSTONE_GIT' in config_host and 'CONFIG_LATX_DEBUG' not in config_host
  test_ir1_decode = executable(
    'test-ir1-decode',
    files('test-ir1-decode.c') + genh,
    include_directories: include_directories(
      '../..', '../../target/i386/latx/include',
    ),
    dependencies: [glib, qemuutil, capstone_git],
    build_by_default: false,
  )
  test('test-ir1-decode', test_ir1_decode, suite: 'lat-pr-fast', timeout: 30)
endif

# Each case compiles assertion-enabled and NDEBUG fixtures at runtime.
# Give these compilations separate test budgets when running under QEMU.
foreach cleanup_case : ['thread', 'netlink', 'clone', 'publication']
  test(
    'test-latx-thread-cleanup-' + cleanup_case,
    python,
    args: [files('test-latx-thread-cleanup.py'), '--repo', project_source_root,
           '--case', cleanup_case],
    suite: 'lat-pr-fast',
  )
endforeach

test(
  'test-latx-seccomp-lifetime',
  python,
  args: [files('test-latx-seccomp-lifetime.py'), project_source_root],
  suite: 'lat-pr-fast',
)

test(
  'test-lat-ci-matrix',
  python,
  args: [files('../ci/test_lat_ci_matrix.py'), 'MatrixSelectionTest'],
  suite: 'lat-pr-fast',
)

test(
  'test-latx-version',
  python,
  args: [files('../ci/test_lat_ci_version.py'), 'LatxVersionTest'],
  suite: 'lat-pr-fast',
)
