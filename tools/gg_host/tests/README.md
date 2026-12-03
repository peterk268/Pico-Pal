# GG / SMS test files

`tools/gg_host/run_tests.sh` expects these in `GG/tests/` (git-ignored: none of
them are ours). Scripts for the menu-driven ROMs live next to this file.

| Path in `GG/tests/` | What | Where from |
|---|---|---|
| `cpm/prelim.com`, `cpm/zexdoc.cim`, `cpm/zexall.cim` | Frank Cringle's Z80 exercisers (CP/M) | `roms/` of github.com/superzazu/z80 |
| `fuse/tests.in`, `fuse/tests.expected` | Fuse's per-instruction Z80 tests (registers, T-states, memory) | `tests/fuse/` of github.com/floooh/chips-test |
| `sms/zexdoc.sms`, `sms/zexall.sms` | ZEXDOC / ZEXALL 0.20 for the SMS (writes its log to cart RAM) | SMS Power! (source: github.com/maxim-zhao/zexall-sms) |
| `sms/VDPTEST.sms` (+ `VDPTest-ReadMe.txt`) | FluBBa's SMS VDP Test 1.31 | SMS Power! (source: github.com/FluBBaOfWard/SmsVdpTest) |
| `sms/SMSTestSuite.sms` | sverx's SMS Test Suite 0.38 | github.com/sverx/SMSTestSuite releases |
| `sms/VCounterTest-SMS-1.00_TEST.SMS`, `sms/TEST.SMS`, `sms/Porttest.sms`, `sms/PFR_Detect200.sms`, `sms/bgtest.sms`, `sms/sms-sound-test.sms`, `sms/smspal.sms` | Charles MacDonald's V counter test, port / paging / background / sound / palette tests | SMS Power! |

The `sms/` set was taken from the `local-assets/sms_test_roms` corpus of
github.com/leonardo201800478/sega-emulator at commit a76d9a4 (since removed
there), which collected them from SMS Power!. smspower.org itself sits behind a
browser check, so it cannot be fetched from a script.

Scripts (`vdptest.txt`, `vcounter.txt`): `F1 F2 BUTTONS` holds buttons for
frames [F1, F2) (`1 2 S P U D L R`); see `gg_host.c`.
