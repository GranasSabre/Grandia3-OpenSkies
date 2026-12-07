# Local co-op: shared-input prototype (0.1)

This PC-only experimental change is the input foundation for local multiplayer.
It is disabled by default and does not change the original game data or saves.

## How to use

1. Build the PC executable using the existing LLVM-MinGW/Ninja toolchain and
   generated sources (`python build.py --out=coop`).
2. Connect two to four controllers exposed to the game as XInput devices.
3. Open F1, choose Multiplayer (L1/R1 or Q/E), enable Local co-op and select
   the number of player slots. Close the menu to save the settings.
4. All selected controllers can operate the original game and the F1 overlay.
   Back+Start opens the overlay from any enabled XInput controller. Slots are
   XInput indices 0 through N-1; slot 0 is the host. A missing slot is ignored.

`grandia3.ini` settings:

```ini
[Multiplayer]
coop_enabled = 0
coop_players = 2
```

The keyboard still works as before. In shared mode, game buttons are combined,
opposite D-pad directions cancel, triggers use the largest value, and each
analog stick is assigned independently to the first active controller until
it returns within its deadzone or disconnects. Simultaneous new stick input
is resolved by lower controller index. The host retains controller shortcuts
for savestates and fast-forward; chords cannot be constructed across controllers.
The original per-button mapping is shared. In solo mode the existing XInput / HID
controller path remains available.

## Scope and known limitations

- This is shared control of a single virtual PS2 controller, **not yet** character
  ownership. All controllers can still move in the field and select battle actions.
- The host-only exploration option requires reliable detection of the game's
  own menus versus exploration. No guessed memory addresses or hooks are used.
- Native PlayStation HID support is still solo-only; for shared mode use Steam
  Input, Proton or other software that exposes each controller as XInput.
- Rumble remains on the original controller path; per-character rumble, ownership
  indicators, explicit controller assignment and Android support are future work.
- No new executable, generated game code, or copyrighted game resources are added.

## Tests

Platform-independent input merger:

```sh
c++ -std=c++20 -Wall -Wextra -Werror -pedantic tools/coop_input_test.cpp -o /tmp/coop_input_test
/tmp/coop_input_test
```

Manual integration checklist (requires a compiled game and controllers):

- [ ] With co-op disabled, keyboard and original controller work normally.
- [ ] With two controllers, both can navigate the title menu, inventory and F1.
- [ ] One controller holding Back and another holding Start does not open F1.
- [ ] Back+Start on either controller opens and closes F1.
- [ ] Changing the enable option while holding confirm does not toggle it twice.
- [ ] Opposite D-pad directions cancel, sticks hand over after returning to neutral.
- [ ] Unplugging a controller does not leave stuck directions or buttons.
- [ ] Only slot 0 can trigger the reserved save/load/fast-forward shortcuts.
- [ ] Four selected controllers can all send commands; unused slots cannot.
- [ ] Settings persist after restarting; disabling restores solo input.

The unit tests and build-file generation were run; full Windows compilation and
in-game tests remain to be performed with the project's toolchain and game data.
