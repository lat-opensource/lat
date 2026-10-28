latx_integration_tests = []

subdir('registrations/cpu')

if host_machine.cpu_family() == 'loongarch64'
  subdir('registrations/avx')
  subdir('registrations/x11-kzt')
  subdir('registrations/sandbox')
  subdir('registrations/fpu')
  subdir('registrations/process')
  subdir('registrations/aes')
  subdir('registrations/namespace')
  subdir('registrations/process-vm')
  subdir('registrations/prctl')
  subdir('registrations/seccomp')
  subdir('registrations/hbr')
  subdir('registrations/signal-df')
  subdir('registrations/xlat')
endif

subdir('registrations')
