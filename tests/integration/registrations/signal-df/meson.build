if 'latx-i386' in emulators
  latx_integration_tests += [{
    'name': 'test-signal-direction-flag-i386',
    'runner': find_program('../../test-signal-direction-flag-i386.sh'),
    'args': [
      emulators['latx-i386'],
      files('../../signal-direction-flag-i386.S'),
    ],
  }]
endif
