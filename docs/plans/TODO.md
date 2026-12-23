# TODO

Work that was decided to be done later. Each entry says what is missing, why
it was put off, and enough to pick it up without the conversation it came
from. Remove an entry when it is done.

## An end-to-end test of ACPI events

**Added:** 2026-12-23, with the fix of D-77 (`[wth] create the init worker
before any other one`).

**What is missing.** Until that commit, the two worker threads of the ACPI
module (`acevents`, `acmain`, created in `modules/acpi/osl_tasks.c`) never
ran a job. Now they do, and all the deferred work of ACPICA goes through
them: the methods of the general purpose events (GPEs) and the notifications
to the devices. The commit was tested by its two selftests only:

- `wth_all`: every worker thread of the system runs a job enqueued on it;
- `wth_self`: a job can enqueue another job on its own worker, which is what
  ACPICA does when the job that runs a GPE's method queues the one that
  re-enables the GPE.

The path of a real event, from the interrupt to the method and back to the
GPE enabled again, was not run with that commit. It was run by hand before
the last change to `wth_enqueue_on()`, on builds without that function's
debug check, and it worked there.

**Why it was put off.** The owner's decision: a quick round of tests for the
change itself, and the end-to-end test another day. No test in the tree
raises an ACPI event today.

**How to do it by hand.** Two builds: a default debug one and a release one.

```
qemu-system-i386 -m 128 -display none -serial stdio \
    -monitor unix:/tmp/mon,server,nowait -no-reboot -enable-kvm -cpu host \
    -kernel build/tilck -initrd build/fatpart -append -sercon
```

1. *A GPE with a method, on the default machine.* At the shell prompt, in
   the monitor, about two seconds apart: `device_add e1000,id=n1`,
   `device_add e1000,id=n2`, `device_del n1`. Then a shell command, then
   `system_powerdown`.
   - Right: `ACPI: got GPE #1` after each of the three, the shell answers,
     the machine powers off.
   - The workers do not run (as before D-77): the line shows after the first
     command only. The power-off works anyway: it does not use the workers.
   - The self-enqueue is refused (D-77's first form, on a debug kernel): a
     panic after the first command, `Expected TO BE in an IRQ handler`.
2. *The same on q35.* Add `-machine q35 -device
   pcie-root-port,id=rp1,chassis=1 -device pcie-root-port,id=rp2,chassis=2`,
   then `device_add e1000,id=n1,bus=rp1` and `device_add
   e1000,id=n2,bus=rp2`. Two GPE lines are expected.
3. *A notification to a device's handler.* Add `-acpitable file=ssdt.aml`,
   with a table that has two power button devices, where a method of the
   second, evaluated while the ACPI module walks the namespace, notifies the
   first. No monitor command is needed.
   - Right: at boot, `ACPI: power button notify event, device: 0x..., val:
     0x80`.
   - Wrong: the line is missing.

   The table used was written byte by byte. This is the same in ASL, not
   compiled:

   ```
   DefinitionBlock ("", "SSDT", 2, "TILCK ", "NOTIFY  ", 1)
   {
       Scope (\_SB)
       {
           Device (PBT0) { Name (_HID, EisaId ("PNP0C0C")) }
           Device (PBT1)
           {
               Name (_HID, EisaId ("PNP0C0C"))
               Method (_UID) { Notify (\_SB.PBT0, 0x80) Return (One) }
           }
       }
   }
   ```
4. *The workers at a glance.* In `dp`, key `5` (tasks): `acevents` and
   `acmain` must be in state `s` (sleeping), not `r`.

**What an automated test needs.** The QEMU monitor, for `device_add`. The
runner of the interactive tests already talks to it (`tests/runners/lib/
qmp.py`); the system tests do not.

**To look at in the same round.**

- A level-triggered GPE whose method does not clear its source: before D-77
  it was cut off after the first event, as nothing re-enabled it; now it
  fires again and again. Inferred from the code, not seen. It is the first
  thing to check on real hardware.
- `AcpiOsExecute()` stops the kernel when the 64-job queue of a worker is
  full, in release builds too.
- The handler of the power button devices (`modules/acpi/powerbtn.c`) only
  prints a line.
