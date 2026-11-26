# Screamer (AWACS) audio forward-port: plan

**Source:** `/home/family/src/qemu-petermaydal`, branch `screamer`. It holds
9 WIP commits by Mark Cave-Ayland (2016–2021), rebased onto v7.2.0-rc4
(`ea3a008d2d`). Older copies of the same series are on `origin/screamer-old`
(2016), `origin/screamer-ppc-next` (2018) and `origin/screamer-5.1` (2020).

**Target:** this tree, `master` (`d2f99dc8dd`, Nov 2026).

There are two independent problems, and either one blocks working sound:

1. **OpenBIOS:** the guest firmware has to tell the OS that the sound
   hardware exists.
2. **QEMU port:** the device model has to build and run on today's QEMU APIs.

---

## 1. The OpenBIOS problem

### Why it matters

Mac OS and Linux (`snd_powermac`) find the sound chip through the Open
Firmware device tree, not by probing for it. They expect a
`/pci/mac-io/davbus` node with a `sound` child. Without that node, the QEMU
device can be perfectly correct and the guest still never uses it.

### Current state

| | Upstream `pc-bios/openbios-ppc` (this tree) | Branch `pc-bios/openbios-ppc` |
|---|---|---|
| Version string | OpenBIOS 1.1 | OpenBIOS 1.1 |
| Size | ~677 KB | ~1.7 MB |
| Symbols | stripped | **not stripped, with `debug_info`** |
| `davbus` / `sound` nodes | **none** | present |

- The branch adds only the **binary**. The OpenBIOS source changes are not
  in the QEMU repo, `roms/openbios` is not checked out in either tree, and
  the submodule pointer (`0e0afae6`) is the stock one for v7.2.
- The binary still contains these symbols and strings:
  - functions `davbus_init` and `screamer_init` in
    `/home/build/src/openbios/openbios.git/openbios/drivers/macio.c`
  - node paths `%s/mac-io/davbus` and `%s/davbus` (under `soundbus`), plus
    `%s/sound`
  - properties `AAPL,sndio-plugin-id`, `AAPL,requested-priorities`,
    `AAPL,clock-id`, `soundchip`, `sub-frame`, `object-model-version`,
    `built-in`, `driver-ptr`, `driver-ref`
  - values `dav au45au49` and `343S0184` (the AWACS part number)

### Investigation result (2026-11-24): source found, so use option A

- `https://github.com/mcayland/openbios` has branches `screamer`,
  `screamer.old` and `screamer-v9.1.0`. All three carry the **same single
  commit**, "macio: add awacs/screamer device" (Mark Cave-Ayland,
  2019-08-22): `drivers/macio.c` +138, `drivers/pci.c` +4.
- The extra "WIP: timer" / "WIP: revert timer change" commits on
  `screamer-v9.1.0` cancel out (no net diff).
- The commit cherry-picks **cleanly** onto `e5ac46dd`, the `roms/openbios`
  revision this tree uses. The working clone is `/home/family/src/openbios`
  (upstream `master` = `e5ac46d`), with remote `mcayland` and local branch
  `screamer-mcayland` (= `mcayland/screamer-v9.1.0`; the patch is
  `3d3c61d`).
- The patch creates `mac-io/davbus` (`soundbus`) with a `sound`
  (`soundchip`, compatible `screamer`/`awacs`) child, on both Heathrow and
  KeyLargo, and adds `interrupt-parent` for davbus in `pci.c`.
- Review findings:
  - the `sound-objects` length is hardcoded as 0x3e4, but the literal is
    0x3e5 bytes, so the trailing NUL is cut off
  - the old-world `driver-ptr` / `driver-ref` / `*-plugin-id` values are
    runtime pointers copied from a real Mac's device tree
  - the node is created unconditionally, even when QEMU has no screamer
    device

  Details are in the review discussion. These are local-experiment fixes.

### Local OpenBIOS branch `screamer-local` (in `/home/family/src/openbios`)

| Commit | What |
|---|---|
| `1345dcc` | Mark's `3d3c61d` cherry-picked onto `e5ac46d` |
| `b63af4c` | `sound-objects` length fixed (static array, `sizeof - 1`) |
| `7415c1b` | davbus is created only if fw_cfg `FW_CFG_PPC_HAS_SCREAMER` (`FW_CFG_ARCH_LOCAL + 0x0c`) is non-zero; `pci.c` skips `interrupt-parent` when the node is absent |

**Build:** `./config/scripts/switch-arch ppc && make` produces
`obj-ppc/openbios-qemu.elf`, 677,200 bytes, with 0 warnings in
`obj-ppc/build.log` (Debian `gcc-powerpc-linux-gnu` 14.2, built
2026-11-24).

**Smoke test** with Debian `qemu-system-ppc` 10.0.13 and `-bios`: both
`mac99` and `g3beige` reach the `0 >` prompt. `dev /pci/mac-io ls` shows
the usual nodes and no `davbus`, which is expected because this QEMU
doesn't set `FW_CFG_PPC_HAS_SCREAMER`. There's no `set_property: NULL
phandle` message. Seeing the node *created* needs a QEMU built with the
key (below).

### Device-tree verification (2026-11-24)

**Setup:**
- QEMU branch `screamer-fwcfg` (`76b82ed3e2`) = `master` plus the 6-line
  key change below, which sets the key **unconditionally**. There's still
  no screamer device, so mac-io +0x14000 is unbacked; this branch is for
  device-tree inspection only.
- Build: `build-screamer/`, `../configure --target-list=ppc-softmmu
  --disable-docs --disable-werror`, `ninja qemu-system-ppc`, 0 warnings.
- Run: `build-screamer/qemu-system-ppc -M <m> -bios
  /home/family/src/openbios/obj-ppc/openbios-qemu.elf -nographic -prom-env
  'auto-boot?=false'`, then at the `0 >` prompt:
  `dev /pci/mac-io ls`, `dev /pci/mac-io/davbus .properties`,
  `dev /pci/mac-io/davbus/sound .properties`.

**Results:**

| Check | mac99 | g3beige |
|---|---|---|
| `davbus@14000` present under mac-io | yes | yes |
| `reg` | `14000/1000 8800/100 8900/100` | same |
| Interrupts | `interrupts` = `<18 1> <9 0> <a 0>` | `AAPL,interrupts` = `11 8 9` |
| `interrupt-parent` | → `interrupt-controller@40000` (OpenPIC) | n/a (old world) |
| `AAPL,address` | n/a | `81094000 81088800 81088900`; mac-io BAR is `81080000`, so correct |
| `sound` child | compatible `{"screamer","awacs"}`, model `343S0184`, `sample-rates` 22050/44100 | same, plus the hardcoded `driver-ptr` / `*-plugin-id` values |
| `sound-objects` | decodes as **13 strings** | n/a (old world) |
| `NULL phandle` message | none | none |

**Compared with the branch's prebuilt firmware** (`pc-bios/openbios-ppc`
from qemu-petermaydal `screamer`), on the same QEMU:
- **g3beige:** davbus and sound properties are identical.
- **mac99:** there are only two differences.
  1. The `interrupt-parent` handle value differs, because it's a
     build-specific address; both point at the OpenPIC.
  2. The prebuilt firmware shows `sound-objects` as a raw hex dump,
     `-- 3e4 : 69 6e 69 74 …`, because the last entry has no terminator,
     so Open Firmware can't decode the property as a string list. Our
     build decodes it into 13 strings, which confirms `b63af4c` fixes a
     real bug that Mac OS 9/X would also have seen.

**Not verified yet** (needs the device port or a real-hardware reference):
- whether guests actually bind to the node: Linux `snd_powermac`, Mac OS
  9 Sound Manager
- whether the interrupt numbers match real Beige G3 / B&W G3 device trees
- whether the old-world hardcoded pointers cause the startup hangs Mark
  mentioned

**Matching QEMU-side change.** For the minimal branch it's done
unconditionally (`screamer-fwcfg`). For the device port (section 2c step
3), only advertise the key when the screamer device actually exists:

```c
/* include/hw/ppc/ppc.h */
#define FW_CFG_PPC_HAS_SCREAMER (FW_CFG_ARCH_LOCAL + 0x0c)

/* hw/ppc/fw_cfg.c, fw_cfg_arch_key_name() table */
{FW_CFG_PPC_HAS_SCREAMER, "has_screamer"},

/* hw/ppc/mac_oldworld.c and hw/ppc/mac_newworld.c, next to the other
 * fw_cfg_add_*() calls */
fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_HAS_SCREAMER, 1);
```

QEMU returns 0 for unset keys (`fw_cfg_data_read()`: `e->data == NULL`
gives `value = 0`), so firmware built from this branch is safe on QEMU
without the device. The reverse doesn't hold: a QEMU with the device but
stock OpenBIOS simply has no sound node.

### Options (best first)

Option A was chosen and is done. The options are kept below for
reference.

**A. Find the real OpenBIOS source.** Recommended.
- Check Mark Cave-Ayland's public OpenBIOS trees (GitHub / openfirmware.info
  mirrors) for a `screamer` or `davbus` branch.
- If found, rebase it onto the OpenBIOS commit that this tree's
  `roms/openbios` points at (`e5ac46dd`), build with the OpenBIOS
  cross-build container, and drop the result into `pc-bios/openbios-ppc`
  locally.
- **Pros:** current firmware fixes plus sound. **Cons:** depends on that
  branch still existing.

**B. Rebuild the patch from the unstripped binary.**
- Use `powerpc-linux-gnu-objdump -d -l` and `readelf --debug-dump=info` on
  the branch blob. Because it has DWARF, this gives function boundaries,
  source line numbers and the full set of property names and values.
- Rewrite `davbus_init()` / `screamer_init()` in current OpenBIOS
  `drivers/macio.c`, modelled on the existing `escc_init()` / `ob_macio_*`
  helpers. It's small: one node, a few `reg`, `interrupts` and `AAPL,*`
  properties, and a `sound` child.
- Compare against a real Beige G3 / B&W G3 device-tree dump. Mac OS 9 is
  picky about `AAPL,*` and `sound-objects`.
- **Pros:** fully under our control. **Cons:** a few days of firmware work.

**C. Ship the branch blob as-is.** Quick test only.
- Copy the branch's `openbios-ppc` and run with `-bios`.
- Fine for a first "does the device make noise" check, but the blob is a
  2021-era OpenBIOS that's missing years of fixes, so there's a risk of
  regressions on current QEMU (CUDA/PMU, PCI and NVRAM layout changes).

**D. Add the node without changing OpenBIOS.**
- Inject the node through fw_cfg plus a small Forth snippet, or patch the
  device tree at boot.
- OpenBIOS has no generic mechanism for this today, so this ends up as
  firmware work anyway. Not recommended.

### Things to check whichever option is used

- The node's `reg` must match the QEMU MMIO offset: macio BAR + **0x14000**,
  size 0x1000.
- The DBDMA channels must match: TX **0x10** at macio +0x8800 and RX
  **0x12** at +0x8900, since QEMU's `DBDMA_CHANNEL_SHIFT` is 7, giving
  0x80 per channel. The OpenBIOS patch's `DAVBUS_TX_OFFSET` /
  `DAVBUS_RX_OFFSET` match these.
- Interrupts must match the macio IRQ defines (old world: 0x11/0x08/0x09;
  new world: 0x18/0x09/0x0a). Check these against real hardware, because
  the branch's values are unverified.
- Both machines need testing: `g3beige` (old world, Heathrow) and
  `mac99` (new world, OpenPIC).

---

## 2. The QEMU porting problem

### Scope

About 535 lines in total:

| File | Change |
|---|---|
| `hw/audio/screamer.c` | new, 431 lines |
| `include/hw/audio/screamer.h` | new, 63 lines |
| `hw/misc/macio/macio.c` | child object, MMIO at 0x14000, IRQ wiring, DBDMA registration |
| `include/hw/misc/macio/macio.h` | `ScreamerState` member, IRQ defines |
| `hw/audio/Kconfig`, `hw/audio/meson.build`, `hw/ppc/Kconfig` | `CONFIG_SCREAMER`, selected by `MAC_OLDWORLD` / `MAC_NEWWORLD` |

Nothing like this exists upstream, so the port won't conflict with any
existing code. The macio and DBDMA interfaces it uses
(`DBDMA_register_channel`, `DBDMA_io`, `dma_end`, `object_initialize_child`)
are basically unchanged. **Reference model:** `hw/audio/asc.c`, the Mac 68k
sound chip, which already uses the current APIs.

### 2a. Mechanical API changes (needed before it builds)

| Branch (v7.2) | Current master |
|---|---|
| `QEMUSoundCard card` + `AUD_register_card()` | `AudioBackend *audio_be` + `audio_be_check(&s->audio_be, errp)` in realize |
| `AUD_open_out(&s->card, …)` | `audio_be_open_out(s->audio_be, …)` |
| `AUD_write` / `AUD_set_active_out` | `audio_be_write` / `audio_be_set_active_out` |
| `AUD_set_volume_out(v, mute, l, r)` | `audio_be_set_volume_out_lr(be, v, mute, l, r)` |
| `DEFINE_AUDIO_PROPERTIES(S, card)` | `DEFINE_AUDIO_PROPERTIES(S, audio_be)` |
| `dc->reset = …` | Resettable: `rc->phases.hold` |
| `static Property x[] = {…, DEFINE_PROP_END_OF_LIST()}` | `static const Property x[] = {…}`, no terminator |
| `class_init(ObjectClass *, void *data)` | `class_init(ObjectClass *, const void *data)` |
| `softmmu_ss.add(…)` | `system_ss.add(…)` |
| `#include "hw/sysbus.h"`, `"hw/irq.h"`, `"hw/qdev-properties.h"` | `"hw/core/sysbus.h"`, `"hw/core/irq.h"`, `"hw/core/qdev-properties.h"` |
| `#include "audio/audio.h"`, `"hw/hw.h"`, `"sysemu/sysemu.h"` | `"qemu/audio.h"`; drop the other two |
| `TARGET_FMT_plx` in debug prints | `HWADDR_PRIx` (target-independent build) |
| `SCREAMER_DPRINTF` / `printf` | trace events in `hw/audio/trace-events` (optional, but makes debugging easier) |
| duplicate `config MARVELL_88W8618` in `hw/audio/Kconfig` | delete (already defined upstream) |

The `macio.h` include order also needs a look: the branch includes
`hw/audio/screamer.h` from `macio.h`, which pulls the audio headers into
every macio user.

### 2b. Bugs and gaps already in the WIP code

These are not caused by porting, but they're needed for a usable result:

1. **Old-world IRQ wiring bug:** `sysbus_connect_irq(…, 1, …)` is called
   twice, so the RX IRQ is never connected. The second call should use
   index 2.
2. **No VMState**, so savevm/migration silently loses device state. Add a
   `VMStateDescription` for `regs`, `codec_ctrl_regs`, `rate`, `bpos`,
   `ppos` and `buf`. The deferred `DBDMA_io` needs care, because it holds
   pointers.
3. **Voice reopened on every SND_CTRL write:**
   `screamer_update_settings()` calls `AUD_open_out` each time. Only reopen
   when the rate or byte-swap setting actually changes.
4. **RX/capture is a stub.** It zeroes the channel status to avoid a
   Mac OS 9 hang ("FIXME"). Either implement it properly with
   `audio_be_open_in`, or at minimum produce silence and complete the
   descriptors correctly.
5. **The flush handlers write into DBDMA internals** (`ch->current`,
   `ch->regs`) from the device. Check this against the current
   `hw/misc/macio/mac_dbdma.c` flush semantics (the "update DBDMA status
   after FLUSH" commit), and if possible move the logic into the DBDMA
   code. *Done in `a440ecb541`, see port status.*
6. **Buffer and back-pressure logic:** there's a fixed 16 KB buffer and a
   single deferred `DBDMA_io`. If the guest posts a descriptor larger than
   `SCREAMER_BUFFER_SIZE`, it's deferred forever. Clamp the length or split
   the transfer.
7. **Codec register indexing:** `codec_addr` is derived from
   `(val & 0x7fff) >> 12`, giving 0–7, but the readback index
   `(codec_ctrl_regs[7] >> 1) & 0xe` only reaches even registers. Check
   both against the AWACS/Screamer datasheet or the Linux `pmac.c` / `awacs.c`
   drivers.
8. **Reset ordering:** `screamer_reset` opens the voice. With Resettable,
   the voice must be opened in realize and only (de)activated in the hold
   phase, like `asc.c` does.
9. **DMA address space:** the code uses `address_space_memory` directly.
   That's fine for these machines, but the macio DMA AS could be passed in
   instead, which would be cleaner. *Done, see port status.*

### 2c. Suggested order

1. Create a local branch (`screamer-local`) off `master`.
2. Cherry-pick the 8 code commits from the petermaydal `screamer` branch,
   skipping the OpenBIOS-blob commit, or squash them into one. Resolve the
   meson/Kconfig conflicts.
3. Apply the 2a API changes until `--target-list=ppc-softmmu` builds with
   `-Werror`.
4. Fix 2b items 1 and 8. These are the minimum needed for a clean boot.
5. Bring up the firmware side (section 1, option C first for a quick
   check, then A or B).
6. Smoke tests:
   - Linux `snd_powermac` on `mac99` and `g3beige`, playing with
     `speaker-test` / `aplay`
   - Mac OS 9.1/9.2 startup chime and System Beep
   - `-audio driver=none` and `-audio driver=pa` (or `pipewire`), to check
     the backend wiring
7. Then fix 2b items 3, 6 and 7 (audio quality and stability).
8. Then items 2 and 4 (VMState, capture), if they're wanted.
9. Add a qtest that pokes the registers and checks codec status readback.
   Optional. *Done: `tests/qtest/screamer-test.c`, see section 3.*

### Port status (2026-11-24): QEMU branch `screamer-port`

`screamer-port` = `screamer-fwcfg` + `ec785f1c09` "WIP: audio/macio:
forward-port Mark Cave-Ayland's screamer device".

**Done:**
- All 2a API changes. `MACIO` now selects `SCREAMER`, instead of each
  machine selecting it.
- 2b-1: old-world IRQs are now 0/1/2.
- 2b-3: the voice is only reopened when the format changes, and
  `BYTE_SWAP` writes now take effect.
- 2b-6: the buffer is 64 KB, at least the maximum DBDMA `req_count`.
- 2b-7: the readback index is masked with `& 7` (still unverified
  against the datasheet).
- 2b-8: the voice is opened in realize; hold-phase reset.
- **New fix:** volume/mute were applied *before* the codec register was
  stored, so they lagged one write behind.
- `DPRINTF` replaced by `screamer_*` trace events.
- The fw_cfg key comment updated: macio always has a screamer now.

**Verified:**
- Builds with no warnings.
- `check-dt.py`: same on both machines.
- `check-linux.sh`: `snd-powermac` binds on mac99 and g3beige.
- The trace shows the driver's full init sequence talking to the device.

**Playback (`61e40278c1`):** level 3 passes on both machines. It also
fixed the DBDMA IRQ pulse, output A and L/R, the ring buffer, and dropping
deferred requests on stop (see section 3, level 3).

**VMState (`8c92bd870e`):** 2b-2 is done.
- **Saved:** `regs[6]`, `codec_ctrl_regs[8]`, ring `rpos` / `count` /
  `buf[64K]`, and `tx_deferred`.
- **Recomputed in `post_load`:** the rate (from `SND_CTRL`) and the voice
  format; the voice is reopened. Out-of-range ring positions fail the
  load with `-EINVAL`.
- **Deferred `DBDMA_io`:** it can't be migrated (it holds pointers), so
  only a flag is saved. After load, a run-state handler clears the
  channel's `processing` flag and kicks DBDMA, which re-issues the
  current command; DBDMA migrates the command and registers itself.
  Using a run-state handler makes this independent of the DBDMA load
  order.
- Tested with `check-migrate.py` (section 3).

**Capture (`2be4a555d1`):** 2b-4 is done.
- **Data path:** an input voice (same format as playback) feeds a 64K RX
  ring. RX DBDMA requests complete from the ring or are deferred until
  enough samples arrive, which paces capture DMA at the sample rate.
- **Input lifetime:** the input is only active while RX DMA runs, so a
  real host microphone isn't held open. A channel stop drops the deferred
  RX request and buffered samples.
- **Codec reg 0:** controls the source mux (none selected = mute) and the
  gain (1.5 dB steps, maximum = full scale).
- **No-input backends** such as `wav`: opening is tried once, then the
  device feeds silence paced by virtual time.
- **VMState v2:** adds the RX ring, the RX-deferred flag and the input
  state.
- Tested with `check-capture.sh` and with migration during capture
  (section 3).

**DMA flush cleanup (`a440ecb541`):** 2b-5 is done. The device no
longer touches `DBDMA_channel`; `mac_dbdma.c` exports four helpers:

| helper | used for |
|---|---|
| `DBDMA_flush_stops_channel(io)` | in a flush hook: does this control write stop the channel (RUN cleared or PAUSE set)? Applies the write to the old status, since DBDMA updates the status register only after the hook. |
| `DBDMA_report_progress(io)` | write `xfer_status` and `res_count` of the in-flight command to guest memory without completing it (Mark's "update DBDMA status after FLUSH", for Mac OS) |
| `DBDMA_cancel(io)` | abandon the in-flight request (clear `processing`) without completion, interrupt or branch |
| `DBDMA_reissue(dbdma, n)` | migration: abandon the request and kick, so the current command is issued again |

- The single flush hook is split into TX and RX hooks.
- **Bug fixed on the way:** the old write-back ran even with no request
  in flight. It wrote the whole 16-byte `ch->current` to `CMDPTR`, so
  once CMDPTR had moved past a completed command, it copied that command
  over the next descriptor. `DBDMA_report_progress` does nothing unless
  a request is in flight.
- The IDE flush hook (`blk_drain`) and the unassigned-channel hooks are
  unchanged.
- Re-tested: playback, capture (none/wav), migration during playback and
  during capture, and PipeWire capture content all pass on both machines.

**DMA address space:** 2b-9 is done.
- There was no macio DMA address space to pass in: the DBDMA engine,
  IDE and the screamer all used `address_space_memory` directly.
- `mac-dbdma` now has a `dma-mr` link. Realize builds a `dbdma` address
  space from it, falling back to system memory if it isn't set.
  `DBDMA_get_address_space()` exports it.
- DBDMA command fetches and `LOAD_WORD`/`STORE_WORD` use it. So does
  the screamer's data path (set in `macio_screamer_register_dma`), so
  commands and data can't end up in different address spaces.
- macio sets the link to system memory, so behaviour is unchanged.
  `info mtree` shows the `dbdma` address space on both machines.
- **Not chosen:** macio's PCI bus-master address space would be more
  faithful. But then all DMA would depend on guests enabling bus
  mastering on macio, which can't be checked for Mac OS 9 yet.
- **Not changed:** IDE (`hw/ide/macio.c`) still uses
  `address_space_memory`. The tests boot with `-kernel`/`-initrd` and
  never exercise IDE DMA.
- Re-tested: full suite passes on both machines (playback, capture,
  migration during playback and capture, PipeWire content).

**Jack sense:** codec status bits 0-3 now report plugged-in jacks.
- **`jack-sense` property:** a runtime-settable `uint8` (0-15, default 0
  = nothing plugged, the old behaviour). Set it with `-global
  screamer.jack-sense=N` at startup, or `qom-set` on the screamer at
  runtime.
- **What a bit means depends on the machine and OS.** Linux reads bit 2
  (`MASK_LOCONN`, 0x4) as "headphones" for `device-id` 5, which is what
  OpenBIOS reports on both machines. Bit 3 (0x8) is `MASK_HDPCONN` on
  other models.
- **Port change:** a runtime change sets `PORTCHG` (sound control bit 12).
- **Status IRQ** (macio IRQ 0, previously never raised): level =
  (`PORTCHG` and `IEPC`) or (`CNTLERR` and `IEE`). `PORTCHG` and
  `CNTLERR` are now write-1-to-clear, as Linux's `snd_pmac_ctrl_intr`
  expects. Before, the write-back would have stored them.
- **VMState v3** adds `jack_sense` (v2 streams still load).
- **Effect on audio:** with Auto Mute on, Linux mutes output C and
  unmutes A when "headphones" are plugged. The device plays the louder
  unmuted output, so sound continues either way.
- Tested with `check-jack.py` (section 3). The full suite still passes.

**Mac OS 9 (2026-11-25):** Mac OS 9.2.2 boots on mac99 and plays alert
sounds. It needed two fixes, see "Mac OS 9" in section 3:
- **DBDMA:** CONTROL writes now set and clear the device status bits
  S0-S7. Without that, Mac OS hung at "Starting Up…".
- **Screamer:** TX DMA may only run 8 KB ahead of playback, not the whole
  64 KB ring. Before, every sound had a 0.37 s dropout near its start.

### Effort estimate

| Area | Estimate |
|---|---|
| 2a mechanical port, builds and boots | 0.5–1 day |
| 2b correctness fixes (1, 3, 6, 7, 8) | 1–2 days |
| VMState and capture (2, 4) | 1–2 days |
| OpenBIOS, option C (blob) | < 1 hour |
| OpenBIOS, option A (source found and rebased) | 0.5–1 day |
| OpenBIOS, option B (rebuilt from the debug blob) | 2–4 days |

## 3. Testing

The scripts live in `docs/screamer/`. Both default to
`build-screamer/qemu-system-ppc` plus the OpenBIOS `screamer-local`
build, and both can be overridden with `--qemu` / `--bios` or
`QEMU=` / `BIOS=`.

### Level 1: firmware device tree (`check-dt.py`)

- Boots `mac99` and `g3beige` to the `0 >` prompt, runs `dev /pci/mac-io
  ls` and `.properties` on `davbus` and `davbus/sound`, and diffs the
  output against `baseline/dt-<machine>.txt`. Build-specific phandles are
  normalised out of the comparison.
- `--update` rewrites the baseline. A full run takes about 3.5 s; the exit
  code is 1 if anything differs.
- It catches regressions. Checked on 2026-11-24:
  - the branch's prebuilt firmware flags the `sound-objects` hex-dump bug
  - Debian's QEMU (no key) flags the missing `davbus` node

### Level 2: Linux sees and binds the node (`check-linux.sh`)

**Inputs:** Debian ports powerpc packages, extracted with `dpkg-deb -x`
into `KROOT`:
- `linux-binary-7.3.5+deb14-powerpc` (provides
  `usr/lib/modules/<ver>/vmlinuz`)
- `linux-modules-7.3.5+deb14-powerpc`
- `busybox-static` 1.38.0-3

They come from `http://ftp.ports.debian.org/debian-ports/pool-powerpc/`.
Their SHA256 sums match the mirror's `Packages.xz`. That index was fetched
over HTTP and its GPG signature wasn't checked (no ports keyring on this
host), so this proves integrity, not authenticity.

**What it does:**
1. Builds a busybox initramfs containing `snd-powermac` and its deps
   (`soundcore`, `snd`, `snd-timer`, `snd-pcm`). Debian ships no
   `modules.dep` before install, so the deps were taken from each module's
   `depends=` field.
2. Boots with `-kernel/-initrd`, `console=ttyPZ0`. The `pmac_zilog`
   serial driver is built in.
3. Prints the davbus nodes from `/proc/device-tree`, `insmod`s the
   modules, and reports `dmesg` and `/proc/asound/cards`.
4. Powers off. About 40 s of guest time per machine.

**Run:** `KROOT=<dir> OUT=<dir> ./check-linux.sh [mac99] [g3beige]`

**Results (2026-11-24, QEMU `screamer-fwcfg` + OpenBIOS `screamer-local`):**

| | mac99 | g3beige | Control: Debian QEMU 10.0.13, no key |
|---|---|---|---|
| davbus/sound in `/proc/device-tree` | yes, matches the level-1 output | yes, matches | absent |
| `snd-powermac` insmod | ok | ok | ok |
| `/proc/asound/cards` | `PowerMac Screamer Rev 0` | `PowerMac Screamer Rev 0` | `--- no soundcards ---` |
| `/dev/snd` | `controlC0 pcmC0D0c pcmC0D0p timer` | same | `timer` only |

**Conclusion:** the firmware node alone is enough for Linux to bind its
Screamer driver on both machines. `Rev 0` is expected for now: there's no
device at mac-io +0x14000, so codec status reads return 0.

~~Pass criterion: the driver should report Rev 3.~~ **Corrected
2026-11-24:** that criterion was wrong. The Linux driver formats the
`Rev N` card name in `sound/ppc/powermac.c:100` *before*
`snd_pmac_awacs_init()` reads the revision from `codec_stat`
(`awacs.c:896`), so the name says `Rev 0` even on real hardware.

Use `-trace 'screamer_*'` instead. With the port, the driver's
`codec_stat` reads return `0x00403100`: valid bit, Crystal manufacturer
`0x1`, revision `(>>12)&0xf = 3`. It writes all 8 codec registers and sets
up DBDMA channels 0x10/0x12. Playback must then work at level 3.

### Level 3: playback (`check-audio.sh` + `wavtool.py`)

**Extra inputs:** Debian ports `alsa-utils` 1.2.16-1, `libasound2t64`
1.2.16.1-2, `libasound2-data` (from the main Debian mirror, arch `all`),
`libc6` 2.43-7 and `libgcc-s1`, extracted into the same `KROOT`. Their
SHA256 sums match the index; same HTTP/no-GPG caveat as level 2. The guest
only needs `aplay`, `amixer`, `ld.so.1`, `libc`, `libm`, `libasound` and
`/usr/share/alsa`.

**What it does:**
1. `wavtool.py gen` makes two stereo S16_LE tones on the host:
   **440 Hz @ 44100 Hz** and **1000 Hz @ 22050 Hz**, 3 s each.
2. The guest turns `Auto Mute` off, then:
   - plays the 440 Hz tone on **output A only** (`Master`, or `Line out` /
     `Headphone` depending on the driver's mixer layout)
   - plays the 1000 Hz tone on **output C only** (`Speaker` set to
     `100%,0%`, so left only)

   It uses `aplay -v -D plughw:0,0` for both.
3. QEMU records with `-audiodev wav,id=snd0,path=… -global
   screamer.audiodev=snd0`.
4. `wavtool.py analyse` splits the recording into tones and reports
   duration, frequency (zero crossings, which reads about 1% low) and
   left/right RMS.

**Run:** `KROOT=… OUT=… [QEMU_EXTRA="-trace …"] ./check-audio.sh [machines]`

**Final results (2026-11-24, `screamer-port` @ `61e40278c1`):** identical
on mac99 and g3beige.

| Tone | Recorded | Meaning |
|---|---|---|
| 440 Hz @ 44.1 kHz, output A | 0.00–3.00 s, ~440 Hz, RMS L 8485 / R 8485 | full length; 100% volume = unity (12000/√2) |
| 1000 Hz @ 22.05 kHz, output C, L only | 3.0 s, **1000.0 Hz**, RMS L 8442 / R 0 | rate select right, no stretching, L/R right |

`aplay` negotiates **S16_BE** at both rates (native big-endian). The
extra 0.1 s windows at the tone boundaries are partial windows.

**Bugs the test found and fixed** (commit `61e40278c1`):
1. **g3beige interrupt storm / soft lockup.** DBDMA raises IRQs and never
   lowers them. Heathrow reports raw levels, and Linux
   `pmac_pic_get_irq()` ORs in the LEVEL register for every line. Fix:
   the screamer forwards DBDMA IRQs as pulses through a `dbdma-irq` GPIO.
   (IDE avoids this only because Linux doesn't use its DMA IRQ.)
2. **Output A (Linux "Master"/"Line out") not modelled**, and **L/R
   attenuation swapped.** Fix: model both outputs (reg 2/`AMUTE` and
   reg 4/`CMUTE`), using the Linux `awacs.h` bit layout.
3. **Playback stretched** (1000 Hz read as 909–968 Hz). Cause: Mark's
   fill-then-drain buffer left gaps every cycle. Fix: a ring buffer that
   resumes deferred DMA as soon as it fits.
4. **Stale audio replayed** into the next stream. A deferred request
   survived a channel stop. Fix: drop it in the flush hook when the
   control write clears RUN or sets PAUSE (4 drops seen per run).

**Test notes:**
- Linux starts muted with Auto Mute on (`awacs.c`: "on alsa, muted as
  default"), so silence without `amixer` is correct behaviour.
- QEMU's wav backend never finalises the RIFF/data sizes when the guest
  powers off, so `wavtool.py` treats size 0 as "to EOF". It also writes
  nothing while no data flows, so the pauses between plays disappear.

### Migration (`check-migrate.py`)

**Steps:**
1. Uses the level-3 initramfs. The source QEMU records `src.wav` and is
   migrated with HMP `stop` / `migrate "exec:cat > state.bin"` 1.5 s into
   the 440 Hz tone, when the TX DMA is almost always deferred.
2. The destination starts with `-incoming "exec:cat state.bin"`. It comes
   up paused because the source was stopped, so the script sends `cont`.
   It records `dst.wav` and traces `screamer_migrate_resume`.
3. Pass means:
   - migration completed
   - the guest finished with no lockup / BUG / Oops
   - the deferred command was re-issued
   - the recordings analyse cleanly

**Run:** `./check-migrate.py --kroot KROOT --initramfs
OUT/initramfs.cpio.gz [--out DIR] [--machine …] [--at 1.5]`. Monitor
sockets are relative to the output directory, because unix socket paths
are limited to ~108 bytes and the scratch path is long.

**Results (2026-11-24, `8c92bd870e`):** PASS on mac99 and g3beige, with
a state file of ~66 MB.

| | source | destination |
|---|---|---|
| 440 Hz | 0.0–1.2 s | 0.0–1.7 s (+0.1 s boundary): **3.0 s total, no gap or repeat** |
| 1000 Hz, L only | – | 3.0–3.1 s, 997–1000 Hz, R = 0 |
| deferred command re-issued | – | yes |

### Capture (`check-capture.sh`)

**What it does:** the guest records 3 s with `arecord -D plughw:0,0 -f
S16_LE -c 2` at 44100 and at 22050 Hz, then again while `aplay` plays
the 440 Hz tone (full duplex). Each recording reports elapsed time (from
`/proc/uptime`), size and non-zero byte count.

**Pass:** size = rate × 4 × 3 + 44 exactly, elapsed between 2.5 and
4.5 s, content silent.

It runs on two backends:
- `none`: a real input voice that delivers silence
- `wav`: no input voices, so it tests the device's silence fallback; it
  also analyses the playback recorded during full duplex

**Run:** `KROOT=… OUT=… [BACKENDS="none wav"] ./check-capture.sh
[machines]`

**Results (2026-11-24, `2be4a555d1`):** all 12 checks pass (2 machines ×
2 backends × 3 recordings).
- Every size is exact (529,244 / 264,644 bytes); elapsed is 3.4–3.6 s,
  which is 3 s plus `arecord` startup.
- Playback during full duplex: 3.00 s, 440 Hz, L = R = 8485.

**Bugs fixed while testing:**
- The silence fallback first ran at about 2× real time (paced by the
  output's free space).
- `Can not open 'screamer.in'` was logged on every voice reopen.
- (Test bug) WAV files can't hold `S16_BE`.

**Migration during capture:** `check-migrate.py --capture --start "===
CAPTURE-BEGIN" --end "=== CAPTURE-END"` with the capture initramfs
passes on both machines. The deferred RX command (channel 0x12) is
re-issued on the destination, and the interrupted recording completes
with the exact size.

### Capture content (`check-capture-content.sh` + `pw-testnodes.sh`)

**Setup:**
- QEMU is rebuilt with the PipeWire backend: install
  `libpipewire-0.3-dev`, re-run configure, and configure reports
  `PipeWire support: YES 1.4.2`.
- `pw-testnodes.sh up|down|status DIR` creates and removes the temporary
  nodes, all with `priority.session/driver=1` so they never become
  defaults:
  - a `pw-loopback` pair: `qemu-scr-feed` (sink) → `qemu-scr-src`
    (source), which is a virtual microphone
  - a null sink `qemu-scr-sink` for QEMU's playback, so nothing reaches
    the speakers
- A plain `support.null-audio-sink` with `media.class=Audio/Source/Virtual`
  did **not** pass input to its capture ports here, which is why it's a
  loopback.
- The script tears the nodes down on exit (`trap`), and the default
  sink/source were checked to be unchanged.

**What it does:**
1. The host runs `pw-play --target qemu-scr-feed` with a 523 Hz tone.
2. QEMU runs with `-audiodev
   pipewire,id=snd0,in.name=qemu-scr-src,out.name=qemu-scr-sink`.
3. The guest sets `Master Capture Volume` and the `CD`/`Line`/`Mic
   Capture Switch` controls via `amixer cset`, records four 2 s clips,
   and prints each as `base64` on the console (printk quietened).
4. The host decodes and analyses them. A run takes about 70 s per
   machine.

**Results (2026-11-24, `6146bc9c4d`):** identical on mac99 and g3beige.

| clip | expected | recorded |
|---|---|---|
| 44.1 kHz, gain 15, CD on | 523 Hz, full scale | 523.0 Hz, RMS 8485 (input level) |
| 22.05 kHz, gain 15, CD on | 523 Hz, full scale | 522.8–523.2 Hz, RMS 8485 |
| 44.1 kHz, gain 7, CD on | 64/255 ≈ 2130 | 523 Hz, RMS 2133–2185 (varies run to run) |
| 44.1 kHz, no source | silence | all 352,800 bytes zero |

**Bug found:** with no source selected, the first ~0.1 s window still
had RMS 525. The PipeWire backend implements input volume itself
(`qpw_volume_in`; mixeng then skips software volume) and applies mute
asynchronously. Fixed in `6146bc9c4d`: the device zeroes input samples
while the codec reg 0 mux has no source, as the real chip would.

**Run-to-run variation (re-runs on `a440ecb541`):** c3 has read RMS 2133,
2137, 2177 and 2185 in different runs, and one g3beige run showed a 0.1 s
frequency blip at 1.7 s. c1, c2 and c4 have been identical every time.
The device only scales by a fixed factor, so the spread comes from
outside it. I haven't investigated further.

### Jack sense (`check-jack.py`)

**Steps:**
1. Boot the Debian guest with `snd-powermac` loaded and Auto Mute on
   (the default). The guest prints its state:
   - `Headphone Detection`
   - the output A switch: `Master`, or `Line out` on mac99, which Linux
     treats as a G4 AGP
   - the `Speaker` switch
   - the count of the `PMac` control interrupt
2. At each step the host runs `qom-set <screamer> jack-sense N` over the
   monitor, and the guest waits for its state to change.

**Results (2026-11-25):** identical on mac99 and g3beige, all ok.

| step | jack-sense | hp | out A | speaker | irq |
|---|---|---|---|---|---|
| boot | 0 | off | off | on | 0 |
| plug | 4 | on | on | off | 1 |
| extra jack | 12 | on | on | off | 2 |
| unplug | 0 | off | off | on | 3 |

- Exactly one interrupt per change, so the status IRQ is lowered when
  the guest clears `PORTCHG`. There's no interrupt storm on g3beige's
  Heathrow PIC.
- `-global screamer.jack-sense=4` is applied at startup, and 16 is
  rejected.

**Still to do at level 3:**
- Mac OS 9 on g3beige. The install tested below is new-world (mac99)
  only. Booting Mac OS 9 on g3beige needs an old-world ROM image, which
  OpenBIOS doesn't provide.

### Mac OS 9 (`/home/family/macos9`, Mac OS 9.2.2 on mac99)

**Setup:**
- The user's install, `macos9.img`, is never written. Each run boots a
  fresh qcow2 overlay backed by it, with the `run.sh` machine options
  (`mac99,via=pmu-adb,usb=on -cpu g4`, a USB mouse) and our OpenBIOS.
- QEMU runs headless: `-display none`, a wav audiodev and `-trace
  'screamer_*'`.
- It's driven over QMP: `screendump`, `send-key`, and relative mouse
  `input-send-event`.
- The base image has a "did not shut down properly" dialog on every boot
  and an "Apple Monitor Plugins" error. Neither is audio-related.

**Bug 1: hang at "Starting Up…" (DBDMA S0-S7).**
- The Sound Manager starts input DMA on channel 0x12, a ring of
  `INPUT_MORE` commands with `BR_IFSET` to a STOP. It sets `BRANCH_SEL`
  to `0x00010001`.
- To stop input, it sets S0 through CONTROL (`0x00010001`), then spins
  until `ACTIVE` clears. The loop is at guest `0x55a828`, polling
  `0x80008904`.
- `dbdma_control_write` ignored the DEVSTAT half of the mask/value pair,
  so S0 never set, the branch was never taken, and the boot hung forever.
- Mark's RX stub zeroed the channel status, which hid this. That was the
  "FIXME: stop MacOS 9 freezing".
- **Fix:** apply `mask & DEVSTAT` from CONTROL to STATUS (spec
  behaviour: S0-S7 are software-controlled). The qtest `dbdma-devstat`
  covers it.

**Bug 2: 0.37 s dropout at the start of every sound (TX pacing).**
- TX DMA was accepted whenever the 64 KB ring had room, so when a sound
  started, DMA ran a whole ring (16384 frames, 0.37 s) ahead of real
  time.
- Mac OS queues 176-byte (`0xb0`) `OUTPUT_MORE` commands and writes
  samples only just ahead of the DMA position. So the device read
  buffers that weren't filled yet: exactly 16384 frames of zeros, after
  about 0.19 s of sound.
- Linux didn't show this, because ALSA fills whole periods ahead.
- **Fix:** a request is accepted only while less than
  `SCREAMER_TX_LATENCY` (8 KB, ~46 ms at 44.1 kHz) is queued, and it
  must still fit the ring.

**Results after both fixes (2026-11-25):**
- **Boot:** it reaches the Finder. The driver sets 44.1 kHz and enables
  `IEPC` (control `0x4011`), reads codec status `0x403100`, and ramps
  attenuation 15→0 on outputs A and C.
- **Sound control panel:**
  - Alerts: lists the built-in sounds.
  - Output: "Built-in".
  - Input: CD and External Mic.
- **Alert sounds** (Down arrow in the list plays each one), recorded with
  `-audiodev wav`:

| sound | length | peak | mid-sound zero gaps ≥ 2 ms |
|---|---|---|---|
| Glass | 0.66 s | 6944 | none (before the fix: 0.19 s, then 0.37 s of zeros, then the rest, 1.03 s in all) |
| Indigo | 0.40 s | 13108 | none |
| Laugh | 0.25 s | 12951 | none |
| Logjam | 0.90 s | 10816 | none |
| boot alert | 0.27 s | 11212 | none |

  Every sound ends with ~5 ms of zeros before its last sample; that's
  the same in all of them, so it's the sounds' own tails.
- **Rate:** while Mac OS plays, each 10 ms output callback drains
  ~1772 bytes, which is 44.1 kHz stereo real time. With the Input tab
  open, Mac OS sends output in bursts of about 0.1–0.4 s with gaps of
  about 0.5 s. That's the guest's own pattern: the device ring is empty
  between bursts.
- **Not tested:**
  - recording through the Sound Manager (needs an app such as
    SimpleSound)
  - jack sense under Mac OS (it does enable `IEPC`)
  - the old-world pointers

### Register qtest (`tests/qtest/screamer-test.c`)

**How it reaches the device:** no firmware runs under qtest, so the test
maps macio itself:
- it finds macio on the PCI bus through the host bridge's config
  registers (Grackle on g3beige, UniNorth on mac99), by Apple vendor ID
  and class `0xff00`
- it maps BAR0 at `0x81000000`
- registers are little-endian, so it byte-swaps around
  `qtest_writel`/`readl`, as the guest's `stwbrx`/`lwbrx` would

**Interrupts:**
- **g3beige:** the Heathrow PIC latches an event bit on each rising edge
  (screamer IRQs 8 and 17 aren't level-triggered) and shows the current
  level separately. So a pulse reads as "event set, level clear".
- **mac99 (OpenPIC):** the screamer's `sysbus-irq` outputs are
  intercepted, which shows only the current level. An intercept
  disconnects the line from the PIC, so the two methods can't be
  combined.

**Tests (each on both machines):**

| test | checks |
|---|---|
| `codec-status` | status ID bits `0x403100`, jack-sense in bits 0-3, codec-control busy bit reads clear |
| `codec-readback` | codec regs 0-6 read back through reg 7 readback mode; reg 1 recalibrate bit reads clear |
| `control-portchg` | rate/subframe bits read back; `PORTCHG` can't be set by software, is set by a jack change, survives writing 0 and clears on write-back; status IRQ = `PORTCHG && IEPC`, including enabling IEPC with `PORTCHG` already pending; the same jack value again isn't a change |
| `dma-irq-pulse` | an `OUTPUT_LAST` + `INTR_ALWAYS` command on channel 0x10 completes (status RUN+ACTIVE written back, residual 0). g3beige: event latched and level clear; mac99: level clear |
| `dbdma-devstat` | CONTROL sets and clears S0-S7 under its mask, leaving RUN alone. With S0 set and `BRANCH_SEL` = S0, a `BR_IFSET` command branches over the next command to a STOP; `ACTIVE` clears and CMDPTR = the branch target |

**Results (2026-11-25):** 10/10 pass, about 1.5 s with
`meson test qtest-ppc/screamer-test`.

**Checking that it fails on the bugs it targets:**
- With the control register storing `PORTCHG` as written,
  `control-portchg` fails.
- With the DBDMA IRQ raised instead of pulsed (the g3beige storm bug),
  `dma-irq-pulse` fails on both machines.
- With the DBDMA S0-S7 fix reverted, `dbdma-devstat` fails.
- With the code restored, all 10 pass again.

**Limitation:** the codec readback indexing (2b-7) is now pinned down,
but against this implementation, not the datasheet.

## Open questions

- ~~Is the OpenBIOS source for `davbus_init` / `screamer_init` still
  available publicly?~~ Yes: `mcayland/openbios` branch `screamer`
  (see section 1).
- Are the IRQ numbers right for real Beige G3 (Heathrow) and
  B&W G3 / G4 (KeyLargo) machines? The branch values haven't been checked
  against hardware device trees.
- Does Mac OS X (10.2–10.4) use the same node and codec path, or does it
  need `i2s` / Burgundy / Tumbler for `mac99`? Real mac99-class machines
  mostly shipped with Burgundy or Tumbler, not Screamer.

## Full-featured build (`build-full`, installed in `~/macos9/qemu`)

A PowerPC-only build with the same feature set as Debian trixie's
`qemu-system-ppc` (1:10.0.13), for running Mac OS 9 day to day.

- **Flags:** Debian's amd64 options, generated by its
  `debian/extract-config-opts` from `debian/control`. One exception:
  `--enable-glusterfs`, which master no longer has.
- **Configure:**

  ```
  ../configure --prefix=$HOME/macos9/qemu \
    --target-list=ppc-softmmu,ppc64-softmmu --disable-user \
    --enable-tools --enable-modules <Debian flags>
  ```

  It stays relocatable (unlike Debian), so the install folder can be
  moved.
- **Build:** about 11 minutes on 4 cores, no warnings. Install with
  `ninja -C build-full install`.
- **Compared with Debian's binary:** display, audio and block-format
  lists are identical.
  - Ours also has `passt` and devices that are new in master.
  - It lacks `vfio-platform` and friends (removed upstream in
    `762c855439`) and `uefi-vars-*` (master limits these to
    x86_64/aarch64/riscv64/loongarch64).
- **Tested:**
  - `screamer-test` passes 10/10.
  - The Mac OS 9 alert sounds are sample-for-sample identical to
    `build-screamer`.
- **Launch:** `~/macos9/run-screamer.sh` uses this install and still
  passes `-bios` with the patched OpenBIOS, because the installed
  `openbios-ppc` is the stock one.
