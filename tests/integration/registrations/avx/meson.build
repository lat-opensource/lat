if 'CONFIG_LATX_AVX_OPT' in config_host
  foreach guest : [['x86_64', '64'], ['i386', '32']]
    if guest[0] + '-linux-user' in target_dirs
      foreach mode : ['auto', '1']
        latx_integration_tests += [{
          'name': 'test-sse-ymmh-preserve-' + guest[0] + '-' + mode,
          'runner': find_program('../../test-avx-regressions.py'),
          'args': [emulators['latx-' + guest[0]], '--guest-bits', guest[1],
                   files('../../sse-ymmh-preserve.asm')],
          'env': {'LATX_SSE_YMMH': mode, 'LATX_SOFTFPU': '0',
                  'LATX_AVX_CPUID': mode == 'auto' ? '0' : '1',
                  'LATX_SOFTFPU_FAST': '0', 'LATX_VPAES': mode == '1' ? '1' : '0'},
          'timeout': 120,
        }]
      endforeach
      foreach zero : ['0', '1']
        foreach mode : ['off', 'save', 'split']
          source = mode == 'off' ? 'avx-zero-cross-block.asm' : 'sse-ymmh-preserve.asm'
          latx_integration_tests += [{
            'name': 'test-ymmh-' + guest[0] + '-' + mode + '-zero-' + zero,
            'runner': find_program('../../test-avx-regressions.py'),
            'args': [emulators['latx-' + guest[0]], '--guest-bits', guest[1],
                     files('../../' + source)],
            'env': {'LATX_SSE_YMMH': mode == 'off' ? '0' : '1',
                    'LATX_SSE_YMMH_OPT': mode == 'save' ? '0' : '1',
                    'LATX_AVX_ZERO_OPT': zero, 'LATX_SOFTFPU': '0'},
            'timeout': 120,
          }]
        endforeach
      endforeach
      foreach group : ['mask', 'gather']
        foreach lsx : [false, true]
          latx_integration_tests += [{
            'name': 'test-avx-memory-' + group + '-' + guest[0] + (lsx ? '-lsx' : ''),
            'runner': find_program('python3'),
            'args': [files('../../test-avx-memory.py'),
                     emulators['latx-' + guest[0]], files('../../avx-memory-access.asm'),
                     '--guest-bits', guest[1], '--group', group] +
                    (lsx ? ['--lsx'] : []),
            'timeout': lsx ? 600 : 120,
          }]
        endforeach
        foreach lsx : [false, true]
          latx_integration_tests += [{
            'name': 'test-avx-memory-' + group + '-' + guest[0] + (group == 'gather' ? '-mask0' : '-bulk') + (lsx ? '-lsx' : ''),
            'runner': find_program('python3'),
            'args': [files('../../test-avx-memory.py'),
                     emulators['latx-' + guest[0]], files('../../avx-memory-access.asm'),
                     '--guest-bits', guest[1], '--group', group,
                     '--masked-memory', '0'] + (lsx ? ['--lsx'] : []),
            'timeout': lsx ? 600 : 120,
          }]
        endforeach
        foreach masked : ['0', '1']
          latx_integration_tests += [{
            'name': 'test-avx-memory-' + group + '-' + guest[0] + (masked == '0' ? '-aot-0' : '-aot-disabled'),
            'runner': find_program('python3'),
            'args': [files('../../test-avx-memory.py'),
                     emulators['latx-' + guest[0]], files('../../avx-memory-access.asm'),
                     '--guest-bits', guest[1], '--group', group, '--aot',
                     '--masked-memory', masked],
            'timeout': 300,
          }]
        endforeach
      endforeach
    endif
  endforeach
endif

if 'x86_64-linux-user' in target_dirs
  foreach cvt_option : ['0', '1']
    latx_integration_tests += [{
      'name': 'test-avx-conversion-alias-' + cvt_option,
      'runner': find_program('../../test-avx-conversion-alias.py'),
      'args': [emulators['latx-x86_64'], files('../../vcvtpd-register-alias.asm')],
      'env': {'LATX_SOFTFPU': '0', 'LATX_CVT_OPT': cvt_option},
      'timeout': 120,
    }]
  endforeach
  if 'CONFIG_LATX_AVX_OPT' in config_host
    latx_integration_tests += [{
      'name': 'test-vcmpsd-writeback',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': [emulators['latx-x86_64'], files('../../vcmpsd-writeback.asm')],
      'env': {'LATX_SOFTFPU': '0'},
      'timeout': 120,
    }]
    latx_integration_tests += [{
      'name': 'test-f16c-memory-boundary',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': [emulators['latx-x86_64'], files('../../f16c-memory-boundary.asm')],
      'timeout': 120,
    }]
    latx_integration_tests += [{
      'name': 'test-f16c-mxcsr',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': [emulators['latx-x86_64'], files('../../f16c-mxcsr.asm')],
      'timeout': 120,
    }]
    latx_integration_tests += [{
      'name': 'test-f16c-upper-zero',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': [emulators['latx-x86_64'], files('../../f16c-upper-zero.asm')],
      'timeout': 120,
    }]
  endif
  latx_integration_tests += [{
    'name': 'test-ymmh-conditional-save',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../ymmh-conditional-save.asm')],
    'env': {'LATX_SOFTFPU': '0'},
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-sse41-ymmh-preserve',
    'env': {'LATX_SSE_YMMH': '1'},
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../sse41-ymmh-preserve.asm')],
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-xsave64-roundtrip',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../xsave64-roundtrip.S')],
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-avx-compare-jcc',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../vcomis-jcc.S')],
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-xcomis-patterns',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../xcomis-patterns.asm')],
    'timeout': 180,
  }]
  latx_integration_tests += [{
    'name': 'test-ymmh-fused-jcc',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../ymmh-fused-jcc.asm')],
    'timeout': 180,
  }]
  latx_integration_tests += [{
    'name': 'test-vzeroall-pending',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../vzeroall-pending.asm')],
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-ymmh-tb-fallthrough',
    'env': {'LATX_SSE_YMMH': '1'},
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [emulators['latx-x86_64'], files('../../ymmh-tb-fallthrough.S')],
    'timeout': 120,
  }]
  latx_integration_tests += [{
    'name': 'test-avx-single-instruction',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': [
      emulators['latx-x86_64'],
      files('../../avx-single-instruction-boundaries.asm'),
      files('../../avx-scalar-double-alias.asm'),
      files('../../vblendpd-xmm-alias.asm'),
      files('../../vbroadcastsd-memory.asm'),
      files('../../vinsertf128-alias.asm'),
      files('../../vinsertf128-high-pending.asm'),
      files('../../vmovsd-alias.asm'),
      files('../../vperm2x128-immediate.asm'),
      files('../../vpermilpd-ymm-immediate.asm'),
      files('../../vpermilpd-immediate.asm'),
      files('../../vpermilpd-variable.asm'),
      files('../../vmovd-xmm-zero.asm'),
      files('../../vmovss-memory-zero.asm'),
      files('../../avx128-shuffle.S'),
      files('../../avx-ymm-writeback.S'),
      files('../../vpshufd-distinct-regs.S'),
      files('../../vroundps-imm0b.S'),
      files('../../vroundsd-fixed.asm'),
      files('../../vroundss-fixed.asm'),
      files('../../vcvtss2sd-alias.asm'),
      files('../../vcvtdq2pd-ymm-alias.asm'),
      files('../../vcvtsi2sd-alias.asm'),
      files('../../vshufpd-interleave.asm'),
      files('../../avx-regression-extract-alias.S'),
      files('../../avx-regression-narrow-state.S'),
      files('../../avx-regression-fma-alias.S'),
      files('../../avx-regression-vround-alias.S'),
      files('../../avx-regression-vround-boundaries.S'),
      files('../../vround-fixed-equivalence.asm'),
      files('../../vcvtps2dq-alias.c'),
      files('../../vpackus-fast.c'),
      files('../../vpmulhrsw-fast.c'),
      files('../../vpshufb-fast.c'),
    ],
    'timeout': 300,
  }]
  test(
    'test-redundant-xvldi',
    find_program('python3'),
    args: files('../../../latx/test-redundant-xvldi.py'),
    suite: 'latx-integration',
  )
  foreach cache_option : ['0000', '1100', '1101', '1110', '1111']
    latx_integration_tests += [{
      'name': 'test-base-displacement-' + cache_option,
      'runner': find_program('../../test-avx-regressions.py'),
      'args': [emulators['latx-x86_64'],
               files('../../base-displacement.asm')],
      'env': {'LATX_IMM_REG': cache_option, 'LATX_SOFTFPU': '0',
              'LATX_SSE_YMMH': '1'},
      'timeout': 120,
    }]
    test(
      'test-rip-relative-cache-' + cache_option,
      find_program('../../test-avx-regressions.py'),
      args: [emulators['latx-x86_64'],
             files('../../rip-relative-cache.asm')],
      env: ['LATX_IMM_REG=' + cache_option, 'LATX_AVX_PREBUILT='],
      suite: 'latx-integration',
      timeout: 120,
    )
  endforeach
endif

if 'i386-linux-user' in target_dirs
  if 'CONFIG_LATX_AVX_OPT' in config_host
    latx_integration_tests += [{
      'name': 'test-f16c-mxcsr-i386',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': ['--guest-bits', '32', emulators['latx-i386'],
               files('../../f16c-mxcsr.asm')],
      'timeout': 120,
    }]
    latx_integration_tests += [{
      'name': 'test-f16c-upper-zero-i386',
      'runner': find_program('../../test-avx-regressions.py'),
      'args': ['--guest-bits', '32', emulators['latx-i386'],
               files('../../f16c-upper-zero.asm')],
      'timeout': 120,
    }]
  endif
  latx_integration_tests += [{
    'name': 'test-ymmh-conditional-save-i386',
    'runner': find_program('../../test-avx-regressions.py'),
    'args': ['--guest-bits', '32', emulators['latx-i386'],
             files('../../ymmh-conditional-save.asm')],
    'env': {'LATX_SOFTFPU': '0'},
    'timeout': 120,
  }]
endif

foreach guest : [['x86_64', '64'], ['i386', '32']]
  if guest[0] + '-linux-user' in target_dirs
    foreach mode : [['hard', '0', '0'], ['soft', '1', '0'],
                    ['strict', '2', '0'], ['fast', '2', '1']]
      mxcsr_cases = ['mxcsr-mmx-preserve']
      if mode[0] != 'fast'
        # FAST x87 flags still share FCSR; do not treat them as SSE flags.
        mxcsr_cases += ['mxcsr-exceptions']
      endif
      mxcsr_args = [emulators['latx-' + guest[0]], '--guest-bits', guest[1]]
      if mode[0] != 'hard'
        # handle_arg_latx_softfpu disables AOT for all softfpu modes.
        mxcsr_args += ['--jit-only']
      endif
      foreach mxcsr_case : mxcsr_cases
        foreach exception_option : ['0', '1']
          latx_integration_tests += [{
            'name': 'test-' + mxcsr_case + '-' + guest[0] + '-' + mode[0] + '-' + exception_option,
            'runner': find_program('../../test-avx-regressions.py'),
            'args': mxcsr_args + files('../../' + mxcsr_case + '.asm'),
            'env': {'LATX_SOFTFPU': mode[1], 'LATX_SOFTFPU_FAST': mode[2],
                    'LATX_ENABLE_FCSR_EXC': exception_option},
            'timeout': 120,
          }]
        endforeach
      endforeach
    endforeach
  endif
endforeach

test('test-mxcsr-fcsr-model', find_program('python3'),
     args: files('../../test-mxcsr-fcsr-model.py'), suite: 'lat-pr-fast')
