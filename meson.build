project('latx', ['c'], meson_version: '>=0.55.0',
        default_options: ['warning_level=1', 'c_std=gnu99', 'cpp_std=gnu++11', 'b_colorout=auto'] +
                         (meson.version().version_compare('>=0.56.0') ? [ 'b_staticpic=false' ] : []),
        version: run_command('head', meson.current_source_dir() / 'VERSION',
                             check: true).stdout().strip())

project_source_root = meson.current_source_dir()
project_build_root = meson.current_build_dir()

not_found = dependency('', required: false)
if meson.version().version_compare('>=0.56.0')
  keyval = import('keyval')
else
  keyval = import('unstable-keyval')
endif
ss = import('sourceset')
fs = import('fs')

sh = find_program('sh')
cc = meson.get_compiler('c')
config_host = keyval.load(meson.current_build_dir() / 'config-host.mak')
enable_static = 'CONFIG_STATIC' in config_host
# Allow both shared and static libraries unless --enable-static
static_kwargs = enable_static ? {'static': true} : {}

# Temporary directory used for files created while
# configure runs. Since it is in the build directory
# we can safely blow away any previous version of it
# (and we need not jump through hoops to try to delete
# it when configure exits.)
tmpdir = meson.current_build_dir() / 'meson-private/temp'
qemu_datadir = get_option('datadir') / get_option('qemu_suffix')

config_host_data = configuration_data()
genh = []

target_dirs = config_host['TARGET_DIRS'].split()

python = import('python').find_installation()
latc_source_id_args = []
latc_staged_source_id = meson.current_source_dir() / '.latc-source-id'
if fs.exists(latc_staged_source_id)
  latc_source_id_args = ['--source-id', run_command(
    'cat', latc_staged_source_id, check: true).stdout().strip()]
endif
latc_build_id = run_command(
    python,
    meson.current_source_dir() / 'tools/latc/scripts/compute-aot-v2-build-id.py',
    meson.current_source_dir(),
    '--config', meson.current_build_dir() / 'config-host.mak',
    latc_source_id_args,
    check: true,
  ).stdout().strip()
add_project_arguments(
  '-DLATC_BUILD_ID="' + latc_build_id + '"',
  language: ['c', 'cpp', 'objc'],
)

supported_oses = ['linux']
supported_cpus = ['x86', 'x86_64', 'mips', 'mips64', 'loongarch64']

cpu = host_machine.cpu_family()

##################
# Compiler flags #
##################

add_global_arguments(config_host['QEMU_CFLAGS'].split(),
                     native: false, language: ['c', 'objc'])
add_global_arguments(config_host['QEMU_CXXFLAGS'].split(),
                     native: false, language: 'cpp')
qemu_link_args = []
qemu_static_link_args = []
foreach arg : config_host['QEMU_LDFLAGS'].split()
  if arg in ['-static', '-static-pie']
    qemu_static_link_args += arg
  else
    qemu_link_args += arg
  endif
endforeach
add_global_link_arguments(qemu_link_args,
                          native: false, language: ['c', 'cpp', 'objc'])

add_project_arguments('-isystem', meson.current_source_dir() / 'linux-headers',
                      '-isystem', 'linux-headers',
                      language: ['c', 'cpp'])

add_project_arguments('-iquote', '.',
                      '-iquote', meson.current_source_dir(),
                      '-iquote', meson.current_source_dir() / 'include',
                      '-iquote', meson.current_source_dir() / 'disas/libvixl',
                      language: ['c', 'cpp', 'objc'])

link_language = meson.get_external_property('link_language', 'cpp')
add_languages('cpp', required: true, native: false)

###########################################
# Target-specific checks and dependencies #
###########################################

multiprocess_allowed = not get_option('multiprocess').disabled()

m = cc.find_library('m', required: false)
util = cc.find_library('util', required: false)
winmm = []
socket = []
version_res = []
coref = []
iokit = []
emulator_link_args = []
hvf = not_found

accelerators = []
tcg_arch = config_host['ARCH']
if not get_option('tcg').disabled()
  add_project_arguments('-iquote', meson.current_source_dir() / 'tcg' / tcg_arch,
                        language: ['c', 'cpp', 'objc'])

  accelerators += 'CONFIG_TCG'
  config_host += { 'CONFIG_TCG': 'y' }
endif

################
# Dependencies #
################

latx_version = get_option('latx_version')
if latx_version == ''
  latx_version_cmd = run_command(python,
                                 meson.current_source_dir() / 'scripts/latx-version.py',
                                 '--root', meson.current_source_dir(),
                                 '--version', meson.project_version(),
                                 check: false)
  if latx_version_cmd.returncode() == 0
    latx_version = latx_version_cmd.stdout().strip()
  endif
endif
if latx_version == ''
  latx_version = meson.project_version() != '' ? meson.project_version() : 'unknown'
endif

# Only version consumers include this header. A global -D changes every
# compilation command on each revision and defeats ccache's direct mode.
latx_version_data = configuration_data()
latx_version_data.set_quoted('LATX_VERSION', latx_version)
configure_file(output: 'latx-version.h', configuration: latx_version_data)

# The path to glib.h is added to all compilation commands.  This was
# grandfathered in from the QEMU Makefiles.
add_project_arguments(config_host['GLIB_CFLAGS'].split(),
                      native: false, language: ['c', 'cpp', 'objc'])
glib_link_deps = []
if config_host['GLIB_CFLAGS'].contains('/third_party/glib')
  glib_link_deps += [cc.find_library('latx-glib',
                                    dirs: project_source_root / 'build-glib/glib',
                                    static: true)]
endif
glib = declare_dependency(compile_args: config_host['GLIB_CFLAGS'].split(),
                          link_args: config_host['GLIB_LIBS'].split(),
                          dependencies: glib_link_deps)
# override glib dep with the configure results (for subprojects)
meson.override_dependency('glib-2.0', glib)

gnutls = not_found
if 'CONFIG_GNUTLS' in config_host
  gnutls = declare_dependency(compile_args: config_host['GNUTLS_CFLAGS'].split(),
                              link_args: config_host['GNUTLS_LIBS'].split())
endif

libattr_test = '''
  #include <stddef.h>
  #include <sys/types.h>
  #ifdef CONFIG_LIBATTR
  #include <attr/xattr.h>
  #else
  #include <sys/xattr.h>
  #endif
  int main(void) { getxattr(NULL, NULL, NULL, 0); setxattr(NULL, NULL, NULL, 0, 0); return 0; }'''

libattr = not_found
have_old_libattr = false
if not get_option('attr').disabled()
  if cc.links(libattr_test)
    libattr = declare_dependency()
  else
    libattr = cc.find_library('attr', has_headers: ['attr/xattr.h'],
                              required: get_option('attr'),
                              kwargs: static_kwargs)
    if libattr.found() and not \
      cc.links(libattr_test, dependencies: libattr, args: '-DCONFIG_LIBATTR')
      libattr = not_found
      if get_option('attr').enabled()
        error('could not link libattr')
      else
        warning('could not link libattr, disabling')
      endif
    else
      have_old_libattr = libattr.found()
    endif
  endif
endif

rt = cc.find_library('rt', required: false)
libdl = cc.find_library('dl', required: true)
keyutils = dependency('libkeyutils', required: false,
                      method: 'pkg-config', kwargs: static_kwargs)

has_gettid = cc.has_function('gettid')

# Malloc tests

malloc = []
if get_option('malloc') == 'system'
  has_malloc_trim = \
    not get_option('malloc_trim').disabled() and \
    cc.links('''#include <malloc.h>
                int main(void) { malloc_trim(0); return 0; }''')
else
  has_malloc_trim = false
  malloc = cc.find_library(get_option('malloc'), required: true)
endif
if not has_malloc_trim and get_option('malloc_trim').enabled()
  if get_option('malloc') == 'system'
    error('malloc_trim not available on this platform.')
  else
    error('malloc_trim not available with non-libc memory allocator')
  endif
endif

# Check whether the glibc provides statx()

statx_test = '''
  #ifndef _GNU_SOURCE
  #define _GNU_SOURCE
  #endif
  #include <sys/stat.h>
  int main(void) {
    struct statx statxbuf;
    statx(0, "", 0, STATX_BASIC_STATS, &statxbuf);
    return 0;
  }'''

has_statx = cc.links(statx_test)

#################
# config-host.h #
#################

config_host_data.set_quoted('CONFIG_BINDIR', get_option('prefix') / get_option('bindir'))
config_host_data.set_quoted('CONFIG_LATC_LIBDIR', get_option('prefix') / get_option('libdir'))
config_host_data.set_quoted('CONFIG_PREFIX', get_option('prefix'))
config_host_data.set_quoted('CONFIG_QEMU_HELPERDIR', get_option('prefix') / get_option('libexecdir'))
config_host_data.set_quoted('CONFIG_QEMU_LOCALEDIR', get_option('prefix') / get_option('localedir'))
config_host_data.set_quoted('CONFIG_QEMU_LOCALSTATEDIR', get_option('prefix') / get_option('localstatedir'))

config_host_data.set('CONFIG_ATTR', libattr.found())
config_host_data.set('CONFIG_LIBATTR', have_old_libattr)
config_host_data.set('CONFIG_GETTID', has_gettid)
config_host_data.set('CONFIG_MALLOC_TRIM', has_malloc_trim)

config_host_data.set('HAVE_LIBDRM_H', cc.has_header('libdrm/drm.h'))
config_host_data.set('HAVE_DRM_H', cc.has_header('drm/drm.h'))

config_host_data.set('CONFIG_PREADV', cc.has_function('preadv', prefix: '#include <sys/uio.h>'))

ignored = ['CONFIG_QEMU_INTERP_PREFIX'] # actually per-target
strings = ['HOST_DSOSUF', 'CONFIG_IASL']
foreach k, v: config_host
  if ignored.contains(k)
    # do nothing
  elif k == 'ARCH'
    config_host_data.set('HOST_' + v.to_upper(), 1)
  elif strings.contains(k)
    if not k.startswith('CONFIG_')
      k = 'CONFIG_' + k.to_upper()
    endif
    config_host_data.set_quoted(k, v)
  elif k.startswith('CONFIG_') or k.startswith('HAVE_') or k.startswith('HOST_')
    config_host_data.set(k, v == 'y' ? 1 : v)
  endif
endforeach

########################
# Target configuration #
########################

config_all = {}
config_all_disas = {}
config_target_h = {}
config_target_mak = {}

disassemblers = {
  'i386' : ['CONFIG_I386_DIS'],
  'x86_64' : ['CONFIG_I386_DIS'],
  'loongarch' : ['CONFIG_LOONGARCH_DIS']
}

ignored = [ 'TARGET_XML_FILES', 'TARGET_ABI_DIR', 'TARGET_ARCH' ]

actual_target_dirs = []
foreach target : target_dirs
  config_target = { 'TARGET_NAME': target.split('-')[0] }
  config_target += { 'CONFIG_LINUX_USER': 'y' }
  config_target += {
    'CONFIG_USER_ONLY': 'y',
    'CONFIG_QEMU_INTERP_PREFIX':
      config_host['CONFIG_QEMU_INTERP_PREFIX'].format(config_target['TARGET_NAME'])
  }

  actual_target_dirs += target
  config_target += keyval.load('default-configs/targets' / target + '.mak')
  config_target += { 'TARGET_' + config_target['TARGET_ARCH'].to_upper(): 'y' }

  # Add default keys
  if 'TARGET_BASE_ARCH' not in config_target
    config_target += {'TARGET_BASE_ARCH': config_target['TARGET_ARCH']}
  endif
  if 'TARGET_ABI_DIR' not in config_target
    config_target += {'TARGET_ABI_DIR': config_target['TARGET_ARCH']}
  endif

  foreach k, v: disassemblers
    if config_host['ARCH'].startswith(k) or config_target['TARGET_BASE_ARCH'].startswith(k)
      foreach sym: v
        config_target += { sym: 'y' }
        config_all_disas += { sym: 'y' }
      endforeach
    endif
  endforeach

  config_target_data = configuration_data()
  foreach k, v: config_target
    if not k.startswith('TARGET_') and not k.startswith('CONFIG_')
      # do nothing
    elif ignored.contains(k)
      # do nothing
    elif k == 'TARGET_BASE_ARCH'
      # Note that TARGET_BASE_ARCH ends up in config-target.h but it is
      # not used to select files from sourcesets.
      config_target_data.set('TARGET_' + v.to_upper(), 1)
    elif k == 'TARGET_NAME' or k == 'CONFIG_QEMU_INTERP_PREFIX'
      config_target_data.set_quoted(k, v)
    elif v == 'y'
      config_target_data.set(k, 1)
    else
      config_target_data.set(k, v)
    endif
  endforeach
  config_target_h += {target: configure_file(output: target + '-config-target.h',
                                               configuration: config_target_data)}

  config_target_mak += {target: config_target}
endforeach
target_dirs = actual_target_dirs

# This configuration is used to build files that are shared by
# multiple binaries, and then extracted out of the "common"
# static_library target.
#
# We do not use all_sources()/all_dependencies(), because it would
# build literally all source files, including devices only used by
# targets that are not built for this compilation.  The CONFIG_ALL
# pseudo symbol replaces it.

config_all += config_host
config_all += config_all_disas
config_all += {
  'CONFIG_USER_ONLY': true,
  'CONFIG_ALL': true,
}

#####################
# Generated sources #
#####################

genh += configure_file(output: 'config-host.h', configuration: config_host_data)

hxtool = find_program('scripts/hxtool')
qapi_gen = find_program('scripts/qapi-gen.py')
qapi_gen_depends = [ project_source_root / 'scripts/qapi/__init__.py',
                     project_source_root / 'scripts/qapi/commands.py',
                     project_source_root / 'scripts/qapi/common.py',
                     project_source_root / 'scripts/qapi/error.py',
                     project_source_root / 'scripts/qapi/events.py',
                     project_source_root / 'scripts/qapi/expr.py',
                     project_source_root / 'scripts/qapi/gen.py',
                     project_source_root / 'scripts/qapi/introspect.py',
                     project_source_root / 'scripts/qapi/parser.py',
                     project_source_root / 'scripts/qapi/schema.py',
                     project_source_root / 'scripts/qapi/source.py',
                     project_source_root / 'scripts/qapi/types.py',
                     project_source_root / 'scripts/qapi/visit.py',
                     project_source_root / 'scripts/qapi/common.py',
                     project_source_root / 'scripts/qapi-gen.py'
]

tracetool = [
  python, files('scripts/tracetool.py'),
   '--backend=' + config_host['TRACE_BACKENDS']
]
tracetool_depends = files(
  'scripts/tracetool/backend/log.py',
  'scripts/tracetool/backend/__init__.py',
  'scripts/tracetool/backend/dtrace.py',
  'scripts/tracetool/backend/ftrace.py',
  'scripts/tracetool/backend/simple.py',
  'scripts/tracetool/backend/syslog.py',
  'scripts/tracetool/backend/ust.py',
  'scripts/tracetool/format/tcg_h.py',
  'scripts/tracetool/format/ust_events_c.py',
  'scripts/tracetool/format/ust_events_h.py',
  'scripts/tracetool/format/__init__.py',
  'scripts/tracetool/format/d.py',
  'scripts/tracetool/format/tcg_helper_c.py',
  'scripts/tracetool/format/simpletrace_stap.py',
  'scripts/tracetool/format/c.py',
  'scripts/tracetool/format/h.py',
  'scripts/tracetool/format/tcg_helper_h.py',
  'scripts/tracetool/format/log_stap.py',
  'scripts/tracetool/format/stap.py',
  'scripts/tracetool/format/tcg_helper_wrapper_h.py',
  'scripts/tracetool/__init__.py',
  'scripts/tracetool/transform.py',
  'scripts/tracetool/vcpu.py'
)

###################
# Collect sources #
###################

common_ss = ss.source_set()
crypto_ss = ss.source_set()
linux_user_ss = ss.source_set()
qmp_ss = ss.source_set()
qom_ss = ss.source_set()
specific_ss = ss.source_set()
stub_ss = ss.source_set()
trace_ss = ss.source_set()
user_ss = ss.source_set()
util_ss = ss.source_set()

hw_arch = {}
target_arch = {}

###############
# Trace files #
###############

# TODO: add each directory to the subdirs from its own meson.build, once
# we have those
trace_events_subdirs = [
  'crypto',
  'qapi',
  'qom',
  'util',
]
trace_events_subdirs += [ 'linux-user' ]
trace_events_subdirs += [
  'accel/tcg',
  'hw/core',
  'target/i386',
]

if 'CONFIG_LATX' in config_host
  message(config_host['ARCH'])
  if config_host['ARCH'] in ['loongarch64', 'loongarch']
    trace_events_subdirs += ['target/i386/latx']
  endif
endif

subdir('qapi')
subdir('qobject')
subdir('stubs')
subdir('trace')
subdir('util')
subdir('qom')
subdir('crypto')

stub_ss = stub_ss.apply(config_all, strict: false)

util_ss.add_all(trace_ss)
util_ss = util_ss.apply(config_all, strict: false)
libqemuutil = static_library('qemuutil',
                             sources: util_ss.sources() + stub_ss.sources() + genh,
                             dependencies: [util_ss.dependencies(), m, glib, socket, malloc])
qemuutil = declare_dependency(link_with: libqemuutil,
                              sources: genh + version_res)

decodetree = generator(find_program('scripts/decodetree.py'),
                       output: 'decode-@BASENAME@.c.inc',
                       arguments: ['@INPUT@', '@EXTRA_ARGS@', '-o', '@OUTPUT@'])
subdir('target')

common_ss.add(files('cpus-common.c'))

specific_ss.add(files('cpu.c', 'disas.c', 'gdbstub.c'))
specific_ss.add(when: 'CONFIG_TCG', if_true: files(
  'tcg/optimize.c',
  'tcg/tcg-common.c',
  'tcg/tcg-op-gvec.c',
  'tcg/tcg-op-vec.c',
  'tcg/tcg-op.c',
  'tcg/tcg.c',
))
specific_ss.add(when: 'CONFIG_TCG_INTERPRETER', if_true: files('tcg/tci.c'))

# Work around a gcc bug/misfeature wherein constant propagation looks
# through an alias:
#   https://gcc.gnu.org/bugzilla/show_bug.cgi?id=99696
# to guess that a const variable is always zero.  Without lto, this is
# impossible, as the alias is restricted to page-vary-common.c.  Indeed,
# without lto, not even the alias is required -- we simply use different
# declarations in different compilation units.
pagevary = files('page-vary-common.c')
if get_option('b_lto')
  pagevary_flags = ['-fno-lto']
  if get_option('cfi')
    pagevary_flags += '-fno-sanitize=cfi-icall'
  endif
  pagevary = static_library('page-vary-common', sources: pagevary,
                            c_args: pagevary_flags)
  pagevary = declare_dependency(link_with: pagevary)
endif
common_ss.add(pagevary)
specific_ss.add(files('page-vary.c'))

subdir('disas')
subdir('hw')
subdir('fpu')
subdir('accel')
subdir('plugins')

lat_file_digest_inc = include_directories('tools/latc/aot-v2/include')
lat_file_digest_args = []
lat_file_digest_libs = []
if host_machine.system() == 'linux' and host_machine.cpu_family() == 'loongarch64' and cc.has_argument('-mlsx')
  lat_file_digest_args += ['-DLAT_BLAKE3_HAS_LSX=1']
  lat_file_digest_libs += [static_library('lat-file-digest-lsx',
    'tools/latc/aot-v2/common/blake3/blake3_lsx.c',
    c_args: lat_file_digest_args + ['-mlsx'],
    override_options: ['b_lto=false'],
  )]
  if cc.has_argument('-mlasx')
    lat_file_digest_args += ['-DLAT_BLAKE3_HAS_LASX=1']
    lat_file_digest_libs = [static_library('lat-file-digest-lasx',
      'tools/latc/aot-v2/common/blake3/blake3_lasx.c',
      c_args: lat_file_digest_args + ['-mlasx'],
      override_options: ['b_lto=false'],
    )] + lat_file_digest_libs
  endif
endif
lat_file_digest = static_library('lat-file-digest',
  files('tools/latc/aot-v2/common/file-digest.c',
        'tools/latc/aot-v2/common/blake3/blake3.c',
        'tools/latc/aot-v2/common/blake3/blake3_dispatch.c',
        'tools/latc/aot-v2/common/blake3/blake3_portable.c'),
  include_directories: lat_file_digest_inc,
  dependencies: glib,
  c_args: lat_file_digest_args,
)
lat_file_digest_dep = declare_dependency(
  link_with: [lat_file_digest] + lat_file_digest_libs,
  include_directories: lat_file_digest_inc,
)

if 'CONFIG_LATX' in config_host
  lat_aot_runtime_inc = include_directories(
    'tools/latc/aot-v2/include',
    'tools/latc/aot-v2/runtime',
  )
  lat_aot_runtime_map = files('tools/latc/aot-v2/runtime/runtime.map')
  lat_aot_runtime_args = []
  lat_aot_runtime_lsx = []
  if host_machine.system() == 'linux' and host_machine.cpu_family() == 'loongarch64' and cc.has_argument('-mlsx')
    lat_aot_runtime_args += ['-DLAT_AOT_PC_MAP_HAS_LSX=1']
    lat_aot_runtime_lsx += [static_library('lat-aot-pc-map-lsx',
      'tools/latc/aot-v2/runtime/pc-map-lsx.c',
      include_directories: lat_aot_runtime_inc,
      c_args: ['-mlsx'],
      override_options: ['b_lto=false'],
      pic: true,
    )]
  endif
  if host_machine.system() == 'linux' and host_machine.cpu_family() == 'loongarch64' and cc.has_argument('-mlasx')
    lat_aot_runtime_args += ['-DLAT_AOT_PC_MAP_HAS_LASX=1']
    lat_aot_runtime_lsx += [static_library('lat-aot-pc-map-lasx',
      'tools/latc/aot-v2/runtime/pc-map-lasx.c',
      include_directories: lat_aot_runtime_inc,
      c_args: ['-mlasx'],
      override_options: ['b_lto=false'],
      pic: true,
    )]
  endif
  lat_aot_runtime = shared_library(
    'lat-aot-runtime',
    files(
      'tools/latc/aot-v2/runtime/runtime-abi.c',
      'tools/latc/aot-v2/runtime/runtime-entry.S',
      'tools/latc/aot-v2/runtime/elf-validate.c',
      'tools/latc/aot-v2/runtime/module-loader.c',
      'tools/latc/aot-v2/runtime/registry.c',
    ),
    include_directories: lat_aot_runtime_inc,
    dependencies: [libdl, dependency('threads')],
    c_args: lat_aot_runtime_args,
    link_with: lat_aot_runtime_lsx,
    link_args: [
      '-Wl,-z,defs',
      '-Wl,-z,now',
      '-Wl,-z,relro',
      '-Wl,--build-id=sha1',
      '-Wl,--version-script=' + meson.current_source_dir() +
        '/tools/latc/aot-v2/runtime/runtime.map',
    ],
    link_depends: lat_aot_runtime_map,
    soversion: '2',
    install: true,
  )
  lat_aot_runtime_dep = declare_dependency(link_with: lat_aot_runtime)
  if enable_static
    lat_aot_runtime_static = static_library(
      'lat-aot-runtime-static',
      files(
        'tools/latc/aot-v2/runtime/runtime-abi.c',
        'tools/latc/aot-v2/runtime/runtime-entry.S',
        'tools/latc/aot-v2/runtime/elf-validate.c',
        'tools/latc/aot-v2/runtime/module-loader.c',
        'tools/latc/aot-v2/runtime/registry.c',
      ),
      include_directories: lat_aot_runtime_inc,
      dependencies: [libdl, dependency('threads')],
      c_args: lat_aot_runtime_args,
      link_with: lat_aot_runtime_lsx,
    )
    lat_aot_runtime_dep = declare_dependency(link_with: lat_aot_runtime_static)
  endif

  latc_inc = include_directories(
    'include',
    'tools/latc/cfg/include',
    'tools/latc/format',
    'tools/latc/native/include',
    'tools/latc/native/format',
    'tools/latc/aot-v2/include',
    'tools/latc/aot-v2/runtime',
    'tools/latc/aot-v2/compiler',
    'tools/latc/aot-v2/common',
  )
  latc_helper_dir = get_option('prefix') / get_option('libexecdir') / 'latc'
  latc_capstone_root = 'target/i386/latx/capstone_git/'
  latc_capstone = static_library(
    'latc-capstone',
    files(
      latc_capstone_root + 'cs.c',
      latc_capstone_root + 'MCInst.c',
      latc_capstone_root + 'MCInstrDesc.c',
      latc_capstone_root + 'MCRegisterInfo.c',
      latc_capstone_root + 'MCInstPrinter.c',
      latc_capstone_root + 'Mapping.c',
      latc_capstone_root + 'SStream.c',
      latc_capstone_root + 'utils.c',
      latc_capstone_root + 'arch/X86/X86Disassembler.c',
      latc_capstone_root + 'arch/X86/X86DisassemblerDecoder.c',
      latc_capstone_root + 'arch/X86/X86InstPrinterCommon.c',
      latc_capstone_root + 'arch/X86/X86ATTInstPrinter.c',
      latc_capstone_root + 'arch/X86/X86IntelInstPrinter.c',
      latc_capstone_root + 'arch/X86/X86Mapping.c',
      latc_capstone_root + 'arch/X86/X86Module.c',
    ),
    include_directories: include_directories(latc_capstone_root + 'include'),
    c_args: ['-w', '-DCAPSTONE_HAS_X86', '-DCAPSTONE_USE_SYS_DYN_MEM'],
  )
  latc = executable(
    'latc',
    files(
      'tools/latc/compiler/latc.c',
      'tools/latc/compiler/tbset.c',
      'tools/latc/compiler/tbplan.c',
      'tools/latc/compiler/plan-cfg.c',
      'tools/latc/aot-v2/common/tb-key-set.c',
      'tools/latc/aot-v2/compiler/module-pack.c',
      'tools/latc/aot-v2/compiler/module-inspect.c',
      'tools/latc/aot-v2/runtime/elf-validate.c',
      'tools/latc/format/bundle.c',
      'tools/latc/aot-v2/runtime/pe-image.c',
      'tools/latc/native/format/native-image.c',
      'tools/latc/native/format/native-tu-plan.c',
      'tools/latc/native/format/native-tu-audit.c',
      'tools/latc/aot-v2/common/translation-config.c',
      'tools/latc/cfg/src/common.c',
      'tools/latc/cfg/src/elf_image.c',
      'tools/latc/cfg/src/function_symbols.c',
      'tools/latc/cfg/src/got_plt.c',
      'tools/latc/cfg/src/ijmp_resolve.c',
      'tools/latc/cfg/src/cfg_decoder.c',
      'tools/latc/cfg/src/cfg_return_proof.c',
      'tools/latc/cfg/src/cfg_program.c',
    ),
    include_directories: [latc_inc, include_directories(latc_capstone_root + 'include')],
    link_with: latc_capstone,
    dependencies: [glib, lat_file_digest_dep],
    link_args: qemu_static_link_args,
    c_args: [
      '-DLATC_INSTALLED_SCRIPT_DIR="' + latc_helper_dir / 'scripts' + '"',
    ],
    install: true,
  )

  install_data(
    'tools/latc/scripts/compile-aot-v2-module.sh',
    'tools/latc/scripts/compile-native-image.sh',
    'tools/latc/scripts/compile-aot.sh',
    'tools/latc/scripts/link-aot-v2-module.sh',
    install_dir: latc_helper_dir / 'scripts',
    install_mode: 'rwxr-xr-x',
  )
  install_data(
    'tools/latc/aot-v2/include/lat-aot-v2.h',
    install_dir: latc_helper_dir / 'aot-v2/include',
  )
  install_data(
    'tools/latc/aot-v2/compiler/module.map',
    install_dir: latc_helper_dir / 'aot-v2/compiler',
  )

  latcd_inc = include_directories(
    'tools/latc/aot-v2/include',
    'tools/latc/aot-v2/compiler',
    'tools/latc/aot-v2/runtime',
    'tools/latc/aot-v2/common',
  )
  libzstd = dependency('libzstd', required: true)
  latcd = executable(
    'latcd',
    files(
      'tools/latc/latcd/main.c',
      'tools/latc/latcd/protocol.c',
      'tools/latc/latcd/precompile.c',
      'tools/latc/latcd/journal-store.c',
      'tools/latc/aot-v2/runtime/pe-image.c',
      'tools/latc/aot-v2/common/single-current.c',
      'tools/latc/aot-v2/common/tb-key-set.c',
      'tools/latc/aot-v2/common/key-journal.c',
      'tools/latc/aot-v2/common/translation-config.c',
      'tools/latc/aot-v2/compiler/module-inspect.c',
      'tools/latc/aot-v2/runtime/elf-validate.c',
    ),
    include_directories: latcd_inc,
    dependencies: [glib, libdl, libzstd, dependency('threads'), lat_file_digest_dep],
    link_args: qemu_static_link_args,
    install: true,
  )
endif

subdir('linux-user')

linux_user_ss.add(files('gdbstub.c', 'thunk.c'))
specific_ss.add_all(when: 'CONFIG_LINUX_USER', if_true: linux_user_ss)

########################
# Library dependencies #
########################

nm = find_program('nm')
qom_ss = qom_ss.apply(config_host, strict: false)
libqom = static_library('qom', qom_ss.sources() + genh,
                        dependencies: [qom_ss.dependencies()],
                        name_suffix: 'fa')

qom = declare_dependency(link_whole: libqom)

libhwcore = static_library('hwcore', sources: hwcore_files + genh,
                           name_suffix: 'fa',
                           build_by_default: false)
hwcore = declare_dependency(link_whole: libhwcore)
common_ss.add(hwcore)

###########
# Targets #
###########

common_ss.add(qom, qemuutil)

common_ss.add_all(when: 'CONFIG_USER_ONLY', if_true: user_ss)

common_all = common_ss.apply(config_all, strict: false)
common_all = static_library('common',
                            build_by_default: false,
                            sources: common_all.sources() + genh,
                            dependencies: common_all.dependencies(),
                            name_suffix: 'fa')

feature_to_c = find_program('scripts/feature_to_c.sh')

emulators = {}
foreach target : target_dirs
  config_target = config_target_mak[target]
  target_name = config_target['TARGET_NAME']
  arch = config_target['TARGET_BASE_ARCH']
  arch_srcs = [config_target_h[target]]
  arch_deps = []
  syscall_nr_generated = []
  c_args = ['-DNEED_CPU_H',
            '-DCONFIG_TARGET="@0@-config-target.h"'.format(target),
            '-DCONFIG_DEVICES="@0@-config-devices.h"'.format(target)]
  link_args = emulator_link_args

  config_target += config_host
  target_inc = [include_directories('target' / config_target['TARGET_BASE_ARCH'])]
    target_inc += include_directories('linux-headers', is_system: true)
    abi = config_target['TARGET_ABI_DIR']
    target_type='user'
    qemu_target_name = 'qemu-' + target_name
      base_dir = 'linux-user'
      target_inc += include_directories('linux-user/host/' / config_host['ARCH'])
    target_inc += include_directories(
      base_dir,
      base_dir / abi,
    )
      dir = base_dir / abi
      arch_srcs += files(dir / 'signal.c', dir / 'cpu_loop.c')
      if config_target.has_key('TARGET_SYSTBL_ABI')
        syscall_nr_generated = \
          syscall_nr_generators[abi].process(
            base_dir / abi / config_target['TARGET_SYSTBL'],
            extra_args : config_target['TARGET_SYSTBL_ABI']
          )
        arch_srcs += syscall_nr_generated
      endif
    if 'CONFIG_LATX' in config_host
      if config_host['ARCH'] in ['loongarch64', 'loongarch']
        target_inc += include_directories('target/i386/latx/include')
      endif
    endif

  t = target_arch[arch].apply(config_target, strict: false)
  arch_srcs += t.sources()
  arch_deps += t.dependencies()

  target_common = common_ss.apply(config_target, strict: false)
  objects = common_all.extract_objects(target_common.sources())
  deps = target_common.dependencies()

  target_specific = specific_ss.apply(config_target, strict: false)
  arch_srcs += target_specific.sources()
  arch_deps += target_specific.dependencies()

  lib = static_library('qemu-' + target,
                 sources: arch_srcs + genh,
                 dependencies: arch_deps,
                 objects: objects,
                 include_directories: target_inc,
                 c_args: c_args,
                 build_by_default: false,
                 name_suffix: 'fa')

  if get_option('tests').enabled() and \
     target in ['x86_64-linux-user', 'i386-linux-user'] and \
     'CONFIG_LATX_O1' in config_host
    latx_config_regression_test = executable(
      'test-' + target + '-latx-config-regression',
      files('tests/latx/latx-config-regression.c'),
      objects: lib.extract_objects(latx_string_utils, latx_runtime),
      c_args: c_args,
      dependencies: [glib],
      include_directories: target_inc,
    )
    test(
      target + '-latx-config-regression',
      latx_config_regression_test,
      suite: 'lat-pr-fast',
      env: ['ASAN_OPTIONS=detect_leaks=0'],
      timeout: 30,
    )
  endif

  if get_option('tests').enabled() and \
     target == 'x86_64-linux-user' and \
     'CONFIG_LATX_O1' in config_host
    smc_reload_test_c_args = c_args + [
      '-ffunction-sections',
      '-fvisibility=hidden',
      '-I' + (meson.current_build_dir() /
              ('libqemu-' + target + '.fa.p'))
    ]
    smc_reload_test_link_args = [
      '-Wl,--gc-sections',
      '-Wl,--no-export-dynamic'
    ]

    smc_reload_tu_test = executable(
      'test-latx-smc-reload-tu',
      files(
        'target/i386/latx/sbt/tests/smc-reload-tu-test.c',
        'target/i386/latx/sbt/smc_reload.c',
        'target/i386/latx/sbt/aot_smc_reload.c',
        'accel/tcg/tb-jump.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args
    )
    test(
      'latx-smc-reload-tu',
      smc_reload_tu_test,
      suite: 'lat-pr-fast',
    )

    smc_reload_guest_base_test = executable(
      'test-latx-smc-reload-guest-base',
      files(
        'target/i386/latx/sbt/tests/smc-reload-guest-base-test.c',
        'target/i386/latx/sbt/smc_reload.c',
        'target/i386/latx/sbt/aot_smc_reload.c',
        'accel/tcg/tb-jump.c',
        'util/pagesize.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args + ['-Wl,--wrap=mprotect']
    )
    test(
      'latx-smc-reload-guest-base',
      smc_reload_guest_base_test,
      suite: 'lat-pr-fast',
    )

    smc_reload_async_flush_test = executable(
      'test-latx-tb-flush-smc-reload-async',
      files(
        'target/i386/latx/sbt/tests/tb-flush-smc-reload-async-test.c',
        'target/i386/latx/sbt/smc_reload.c',
        'accel/tcg/tb-flush.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args
    )
    test(
      'latx-tb-flush-smc-reload-async',
      smc_reload_async_flush_test,
      suite: 'lat-pr-fast',
    )

    aot_file_publish_test = executable(
      'test-latx-aot-file-publish',
      files(
        'target/i386/latx/sbt/tests/aot-file-publish-test.c',
        'target/i386/latx/sbt/file_ctx.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args + [
        '-Wl,--wrap=fsync',
        '-Wl,--wrap=rename'
      ]
    )
    test(
      'latx-aot-file-publish',
      aot_file_publish_test,
      suite: 'lat-pr-fast',
    )

    aot_cache_reader_test = executable(
      'test-latx-aot-cache-reader',
      files(
        'target/i386/latx/sbt/tests/aot-cache-reader-test.c',
        'target/i386/latx/sbt/aot_reader.c',
        'target/i386/latx/sbt/aot_lib.c',
        'target/i386/latx/sbt/file_ctx.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated, latx_aot_build_id],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc + [include_directories('target/i386/latx')],
      link_args: smc_reload_test_link_args + [
        '-Wl,--wrap=fdopen',
        '-Wl,--wrap=fclose'
      ]
    )
    test(
      'latx-aot-cache-reader',
      aot_cache_reader_test,
      suite: 'lat-pr-fast',
    )

    aot_exit_worker_test = executable(
      'test-latx-aot-exit-worker',
      files(
        'target/i386/latx/sbt/tests/aot-exit-worker-test.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args
    )
    test(
      'latx-aot-exit-worker',
      aot_exit_worker_test,
      suite: 'lat-pr-fast',
    )

    aot_pe_load_address_test = executable(
      'test-latx-aot-pe-load-address',
      files(
        'target/i386/latx/sbt/tests/aot-pe-load-address-test.c',
        'target/i386/latx/sbt/segment.c',
        'target/i386/latx/sbt/aot_lib.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args
    )
    test(
      'latx-aot-pe-load-address',
      aot_pe_load_address_test,
      suite: 'lat-pr-fast',
    )

    aot_shm_syscall_test_body = custom_target(
      'aot-shm-syscall-test-body',
      input: files('linux-user/syscall.c'),
      output: 'aot-shm-syscall-test-body.h',
      command: [python,
                files('target/i386/latx/sbt/tests/extract-shm-syscall-test.py'),
                '@INPUT@', '@OUTPUT@'],
    )
    aot_segment_unmap_test = executable(
      'test-latx-aot-segment-unmap',
      files(
        'target/i386/latx/sbt/tests/aot-segment-unmap-test.c',
        'target/i386/latx/sbt/tests/aot-shm-syscall-test.c',
        'linux-user/latc-aot-v2-runner-stub.c',
        'target/i386/latx/sbt/segment.c',
        'target/i386/latx/sbt/aot_lib.c'
      ) + genh + tcg_trace_genh + [syscall_nr_generated,
                                   aot_shm_syscall_test_body],
      c_args: smc_reload_test_c_args + ['-fdata-sections'],
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args + ['-Wl,--wrap=readlink']
    )
    test('latx-aot-segment-unmap', aot_segment_unmap_test,
         suite: 'lat-pr-fast')

    foreach mode : ['hint', 'noreplace', 'tail', 'disabled']
      test('latx-aot-shm-' + mode, aot_segment_unmap_test,
           args: ['--shm-' + mode], suite: 'latx-integration')
    endforeach

    tb_missing_slot_test = executable(
      'test-latx-tb-missing-slot',
      files('target/i386/latx/sbt/tests/tb-missing-slot-test.c') +
        genh + tcg_trace_genh + [syscall_nr_generated],
      c_args: smc_reload_test_c_args,
      dependencies: [glib],
      include_directories: target_inc,
      link_args: smc_reload_test_link_args,
    )
    test('latx-tb-missing-slot', tb_missing_slot_test, suite: 'lat-pr-fast')

    foreach variant : ['', '-no-tu']
      aot_merge_memory_test = executable(
        'test-latx-aot-merge-memory' + variant,
        files(
          'target/i386/latx/sbt/tests/aot-merge-memory-test.c',
          'target/i386/latx/sbt/tests/aot-file-ctx-test-wrapper.c'
        ) + genh + tcg_trace_genh + [syscall_nr_generated, latx_aot_build_id],
        c_args: smc_reload_test_c_args +
                (variant == '' ? [] : ['-DAOT_MERGE_TEST_NO_TU']),
        dependencies: [glib],
        include_directories: target_inc + [include_directories('target/i386/latx')],
        link_args: smc_reload_test_link_args + [
          '-Wl,--wrap=get_aot_path', '-Wl,--wrap=opendir'
        ]
      )
      test('latx-aot-merge-memory' + variant, aot_merge_memory_test,
           suite: 'lat-pr-fast')
    endforeach
  endif

    execs = [{
      'name': 'latx-' + target_name,
      'sources': [],
      'dependencies': []
    }]
  foreach exe: execs
    exe_name = exe['name']
    latx_link_depends = exe.get('link_depends', [])
    if 'CONFIG_LATX' in config_host
      latx_link_depends += files('latx-dynamic-symbols.list')
    endif

    emulator = executable(exe_name, exe['sources'],
               install: true,
               c_args: c_args,
               dependencies: arch_deps + deps + exe['dependencies'],
               objects: lib.extract_all_objects(recursive: true),
               link_language: link_language,
               link_depends: exe.get('link_depends', []),
               link_args: link_args + qemu_static_link_args)

    emulators += {exe['name']: emulator}

    if get_option('tests').enabled() and \
       'CONFIG_LATX' in config_target
      test(
        target + '-latx-translation-config',
        python,
        args: [files('tests/runtime/test-latx-translation-config.py'),
               emulator.full_path(), target_name],
        depends: emulator,
        protocol: 'exitcode',
        suite: 'lat-pr-fast',
        timeout: 300,
      )
      test(
        target + '-latx-runtime-info',
        find_program('tests/runtime/test-latx-runtime-info.sh'),
        args: [python.full_path(), emulator.full_path(), target_name],
        depends: emulator,
        protocol: 'exitcode',
        suite: 'lat-pr-fast',
        timeout: 300,
      )
      if config_host['GLIB_CFLAGS'].contains('/third_party/glib')
        test(
          target + '-bundled-glib',
          python,
          args: [files('tests/runtime/test-bundled-glib.py'), emulator],
          depends: emulator,
          suite: 'lat-pr-fast',
        )
      endif
    endif

  endforeach
endforeach

# Other build targets

if 'CONFIG_PLUGIN' in config_host
  install_headers('include/qemu/qemu-plugin.h')
endif

subdir('scripts')
subdir('docs')
subdir('runtime')

if get_option('tests').enabled() and host_machine.system() == 'linux'
  if 'latx-x86_64' in emulators and 'latx-i386' in emulators
    test(
      'test-latu-runtime-manager-real',
      find_program('tests/runtime/test-latu-runtime-manager-real.sh'),
      args: [python.full_path(), latu_runtime_manager.full_path(),
             emulators['latx-x86_64'].full_path(),
             emulators['latx-i386'].full_path()],
      depends: [latu_runtime_manager, emulators['latx-x86_64'],
                emulators['latx-i386']],
      protocol: 'exitcode',
      suite: 'lat-pr-fast',
      timeout: 300,
    )
  endif

  latu_install_depends = [latu_runtime_manager]
  foreach name, emulator : emulators
    latu_install_depends += emulator
  endforeach

  test(
    'test-latu-install',
    find_program('tests/runtime/test-latu-install.sh'),
    args: [config_host['NINJA'], project_build_root, get_option('prefix')],
    depends: latu_install_depends,
    protocol: 'exitcode',
    suite: 'lat-pr-fast',
  )
endif

if get_option('tests').enabled() and host_machine.cpu_family() == 'loongarch64' and \
   'CONFIG_LATX_O1' in config_host and 'latx-x86_64' in emulators
  test(
    'test-aot-v2-userns',
    find_program('tools/latc/tests/test-aot-v2-userns.sh'),
    args: [emulators['latx-x86_64'].full_path(),
           meson.current_build_dir() / 'aot-v2-userns-test'],
    depends: [lat_aot_runtime, emulators['latx-x86_64']],
    env: ['LD_LIBRARY_PATH=' + meson.current_build_dir()],
    suite: 'latx-integration',
    timeout: 150,
  )
  test(
    'test-aot-v2-static-vector-fallback',
    find_program('tools/latc/tests/test-aot-v2-static-vector-fallback.sh'),
    args: [latc.full_path(), emulators['latx-x86_64'].full_path(),
           meson.current_build_dir(), '-',
           meson.current_build_dir() / 'static-vector-fallback-test'],
    depends: [latc, lat_aot_runtime, emulators['latx-x86_64']],
    env: ['LD_LIBRARY_PATH=' + meson.current_build_dir()],
    suite: 'latx-integration',
    timeout: 120,
  )
endif

subdir('tests')

#########################
# Configuration summary #
#########################

# Directories
summary_info = {}
summary_info += {'Install prefix':    get_option('prefix')}
summary_info += {'binary directory':  get_option('bindir')}
summary_info += {'library directory': get_option('libdir')}
summary_info += {'libexec directory': get_option('libexecdir')}
summary_info += {'include directory': get_option('includedir')}
summary_info += {'config directory':  get_option('sysconfdir')}
summary_info += {'local state directory': get_option('localstatedir')}
summary_info += {'Doc directory':     get_option('docdir')}
summary_info += {'Build directory':   meson.current_build_dir()}
summary_info += {'Source path':       meson.current_source_dir()}
summary_info += {'GIT submodules':    config_host['GIT_SUBMODULES']}
summary(summary_info, bool_yn: true, section: 'Directories')

# Host binaries
summary_info = {}
summary_info += {'git':               config_host['GIT']}
summary_info += {'make':              config_host['MAKE']}
summary_info += {'python':            '@0@ (version: @1@)'.format(python.full_path(), python.language_version())}
summary(summary_info, bool_yn: true, section: 'Host binaries')

# Configurable features
summary_info = {}
summary_info += {'Documentation':     build_docs}
summary_info += {'user-mode emulation': true}
summary_info += {'plugin support':    config_host.has_key('CONFIG_PLUGIN')}
summary_info += {'QOM debugging':     config_host.has_key('CONFIG_QOM_CAST_DEBUG')}
summary(summary_info, bool_yn: true, section: 'Configurable features')

# Compilation information
summary_info = {}
summary_info += {'host CPU':          cpu}
summary_info += {'host endianness':   build_machine.endian()}
summary_info += {'C compiler':        meson.get_compiler('c').cmd_array()[0]}
summary_info += {'Host C compiler':   meson.get_compiler('c', native: true).cmd_array()[0]}
if link_language == 'cpp'
  summary_info += {'C++ compiler':      meson.get_compiler('cpp').cmd_array()[0]}
else
  summary_info += {'C++ compiler':      false}
endif
summary_info += {'ARFLAGS':           config_host['ARFLAGS']}
summary_info += {'CFLAGS':            ' '.join(get_option('c_args')
                                               + ['-O' + get_option('optimization')]
                                               + (get_option('debug') ? ['-g'] : []))}
if link_language == 'cpp'
  summary_info += {'CXXFLAGS':        ' '.join(get_option('cpp_args')
                                               + ['-O' + get_option('optimization')]
                                               + (get_option('debug') ? ['-g'] : []))}
endif
link_args = get_option(link_language + '_link_args')
if link_args.length() > 0
  summary_info += {'LDFLAGS':         ' '.join(link_args)}
endif
summary_info += {'QEMU_CFLAGS':       config_host['QEMU_CFLAGS']}
summary_info += {'QEMU_LDFLAGS':      config_host['QEMU_LDFLAGS']}
summary_info += {'profiler':          config_host.has_key('CONFIG_PROFILER')}
summary_info += {'latx':              config_host.has_key('CONFIG_LATX')}
summary_info += {'new-world':         config_host.has_key('CONFIG_LOONGARCH_NEW_WORLD')}
summary_info += {'link-time optimization (LTO)': get_option('b_lto')}
summary_info += {'PIE':               get_option('b_pie')}
summary_info += {'static build':      config_host.has_key('CONFIG_STATIC')}
summary_info += {'malloc trim support': has_malloc_trim}
summary_info += {'membarrier':        config_host.has_key('CONFIG_MEMBARRIER')}
summary_info += {'preadv support':    config_host_data.get('CONFIG_PREADV')}
summary_info += {'fdatasync':         config_host.has_key('CONFIG_FDATASYNC')}
summary_info += {'madvise':           config_host.has_key('CONFIG_MADVISE')}
summary_info += {'posix_madvise':     config_host.has_key('CONFIG_POSIX_MADVISE')}
summary_info += {'posix_memalign':    config_host.has_key('CONFIG_POSIX_MEMALIGN')}
summary_info += {'debug stack usage': config_host.has_key('CONFIG_DEBUG_STACK_USAGE')}
summary_info += {'mutex debugging':   config_host.has_key('CONFIG_DEBUG_MUTEX')}
summary_info += {'memory allocator':  get_option('malloc')}
summary_info += {'avx2 optimization': config_host.has_key('CONFIG_AVX2_OPT')}
summary_info += {'avx512f optimization': config_host.has_key('CONFIG_AVX512F_OPT')}
summary_info += {'gprof enabled':     config_host.has_key('CONFIG_GPROF')}
summary_info += {'gcov':              get_option('b_coverage')}
summary_info += {'thread sanitizer':  config_host.has_key('CONFIG_TSAN')}
summary_info += {'CFI support':       get_option('cfi')}
if get_option('cfi')
  summary_info += {'CFI debug support': get_option('cfi_debug')}
endif
summary_info += {'strip binaries':    get_option('strip')}

summary(summary_info, bool_yn: true, section: 'Compilation')

# Targets and accelerators
summary_info = {}
summary_info += {'TCG support':       config_all.has_key('CONFIG_TCG')}
if config_all.has_key('CONFIG_TCG')
  if get_option('tcg_interpreter')
    summary_info += {'TCG backend':   'TCI (TCG with bytecode interpreter, experimental and slow)'}
  else
    summary_info += {'TCG backend':   'native (@0@)'.format(cpu)}
  endif
  summary_info += {'TCG debug enabled': config_host.has_key('CONFIG_DEBUG_TCG')}
endif
summary_info += {'target list':       ' '.join(target_dirs)}
summary(summary_info, bool_yn: true, section: 'Targets and accelerators')

# Crypto
summary_info = {}
summary_info += {'TLS priority':      config_host['CONFIG_TLS_PRIORITY']}
summary_info += {'GNUTLS support':    config_host.has_key('CONFIG_GNUTLS')}
# TODO: add back version
summary_info += {'libgcrypt':         config_host.has_key('CONFIG_GCRYPT')}
if config_host.has_key('CONFIG_GCRYPT')
   summary_info += {'  hmac':            config_host.has_key('CONFIG_GCRYPT_HMAC')}
   summary_info += {'  XTS':             not config_host.has_key('CONFIG_QEMU_PRIVATE_XTS')}
endif
# TODO: add back version
summary_info += {'nettle':            config_host.has_key('CONFIG_NETTLE')}
if config_host.has_key('CONFIG_NETTLE')
   summary_info += {'  XTS':             not config_host.has_key('CONFIG_QEMU_PRIVATE_XTS')}
endif
summary_info += {'crypto afalg':      config_host.has_key('CONFIG_AF_ALG')}
summary(summary_info, bool_yn: true, section: 'Crypto')

# Libraries
summary_info = {}
# TODO: add back version
summary_info += {'libtasn1':          config_host.has_key('CONFIG_TASN1')}
summary_info += {'PAM':               config_host.has_key('CONFIG_AUTH_PAM')}
summary_info += {'ATTR/XATTR support': libattr.found()}
summary(summary_info, bool_yn: true, section: 'Dependencies')

#set latx.conf in /etc/
install_data(
  'configs/latx-x86_64.conf',
  install_dir: get_option('sysconfdir')
)

install_data(
  'configs/latx-i386.conf',
  install_dir: get_option('sysconfdir')
)
