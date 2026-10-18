import os
import sys
import platform as _platform

env = Environment(ENV = os.environ)
env['platform'] = _platform.system().lower()

env["CC"] = os.getenv("CC") or env["CC"]
env["CXX"] = os.getenv("CXX") or env["CXX"]
env["ENV"].update(x for x in os.environ.items() if x[0].startswith("CCC_"))

env.Append(CPPPATH = ['#src'])
env.Append(LIBPATH = ['#src'])
env.Append(CFLAGS = ['-g'])

# ---------------------------------------------------------------------------
# Mjolnir build mode switch.
#
#   scons                -> plain build, locking fix only, no timestamp log,
#                            no classifier, no structured report layer.
#                            Produces libefence.a / libefence.so
#
#   scons timestamp=1    -> same locking fix, PLUS the event log, bug
#                            classifier, and structured SIGSEGV report layer.
#                            Produces libefence_ts.a / libefence_ts.so
#
# Both modes share the exact same source files, the only difference is the
# MJOLNIR_TIMESTAMP preprocessor define and the output library name, so a
# report comparing the two is a true apples-to-apples comparison of the
# locking fix alone versus the locking fix plus the reporting layer.
# ---------------------------------------------------------------------------
timestamp_mode = ARGUMENTS.get('timestamp', '0') == '1'

if timestamp_mode:
    env.Append(CPPDEFINES = ['MJOLNIR_TIMESTAMP'])
    env['MJOLNIR_LIBNAME'] = 'efence_ts'
    print("====================================================")
    print("Compiling Mjolnir for " + env['platform'] + "  [timestamp layer: ON]")
    print("====================================================")
else:
    env['MJOLNIR_LIBNAME'] = 'efence'
    print("====================================================")
    print("Compiling Mjolnir for " + env['platform'] + "  [timestamp layer: OFF]")
    print("====================================================")

if env['platform'] == 'hp-ux':
    env.Append(CFLAGS = ['-Aa', '-D_HPUX_SOURCE', '-DPAGE_PROTECTION_VIOLATED_SIGNAL=SIGBUS'])
elif env['platform'] == 'aix':
    env.Append(CFLAGS = ['-bnso', '-bnodelcsect', '-bI:/lib/syscalls.exp'])
elif env['platform'] == 'sunos':
    env.Append(CFLAGS = ['-Bstatic', '-DPAGE_PROTECTION_VIOLATED_SIGNAL=SIGBUS'])

Export("env")

# Main library
SConscript("#src/SConscript")

# Unit tests / harness
SConscript("#tests/SConscript")
