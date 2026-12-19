# NT-3 Light PC tests

Run everything from the project folder:

```
make test        (cmd)          .\make test      (PowerShell)
```

Needs MSYS2 MinGW gcc (`C:\msys64\mingw64\bin` on the PATH), Python and CMake,
the same tools as the Z3Switch tests.  The first run downloads GoogleTest.

## test/unit: unit tests (GoogleTest + fff)

One test program per module, like Z3Switch's `light_switch/test`:

| Test | Module |
|---|---|
| test_zcl_header | Light/rx/zcl_header.c |
| test_rx_zcl_handler | Light/rx/rx_zcl_handler.c |
| test_rx_zdo_handler | Light/rx/rx_zdo_handler.c |
| test_tx_queue | Light/tx/tx_queue.c |
| test_hal_buttons | Light/hal/hal_buttons.c |
| test_app_button | Light/buttons/app_button.c |
| test_button_actions | Light/buttons/button_actions.c |
| test_hal_leds | Light/hal/hal_leds.c |
| test_app_leds | Light/leds/app_leds.c (+ network status vs. reference/) |
| test_hal_light_sensor | Light/hal/hal_light_sensor.c (lux readings with green off) |
| test_dh_control | Light/nwk_sensors/dh_control.c (daylight harvesting logic, and the loop in simulated rooms) |
| test_dh_debug | Light/nwk_mgmt/dh_debug.c (DH and lux debug unicasts: address rule, bytes on the air, setting the target) |
| test_light_sensor | Light/nwk_sensors/light_sensor.c + dh_control (upgrade, following the master, DH disable and enable, one master per group, suspends, diagnostic packet, global auto commissioning) |
| test_occ_group | Light/occupancy/occ_group.c (one light, and a simulated group of lights) |
| test_occ_diag | Light/nwk_sensors/occ_diag.c (occupancy sensor counts, the diagnostics reply: bytes on the air, unicast only) |
| test_occ_sensor | Light/nwk_sensors/occ_sensor.c Adaptiv part + occ_group + nwk_multicast (bytes on the air) |
| test_light_on_off | Light/nwk_on_off/light_on_off.c (how flashes end, new max level) |
| test_light_levels | Light/utils/light_levels.c (Daintree level mapping, colour split, PWM floor) |
| test_auto_comm | Light/auto_commission/auto_comm.c (group added: received Add Group vs. Adaptiv commissioning; global auto commissioning quiet time) |

How a test is built (see `CMakeLists.txt`):

- The module is compiled as C, straight from `Light/`, with `NT_3_app.h`
  force-included like the firmware build.
- `stubs/` comes first on the include path and replaces the SDK and every
  project module that is not under test.  `stubs/nt3_test_stubs.h` declares
  their types and functions.
- The test fakes (fff `FAKE_*_FUNC`) every function the module calls outside
  itself, and drives the module through its public functions.  Event handlers
  are captured from the fake `..._event_init()` and called directly.

Adding a test: write `test_<module>.cpp`, add an `nt3_test(...)` line to
`CMakeLists.txt` with the module's `.c` files, and add any missing SDK
declarations to `stubs/nt3_test_stubs.h`.  Wrap fakes in `extern "C" { }`, and
use a typedef for function pointer arguments (fff cannot take `void (*)(void)`).

Building by hand:

```
cmake -S test/unit -B test/unit/build -G "MinGW Makefiles"
cmake --build test/unit/build
ctest --test-dir test/unit/build --output-on-failure
```

## test/buttons: button equivalence test

Runs the original button code (`reference/`, before the button refactor, with
the poll-rate fix) and the current code through the same randomized button
sessions in a simulator, and compares every observable effect.  Re-run it
after any change to the button code; a mismatch means the behavior changed.
