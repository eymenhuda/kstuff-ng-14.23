<p align="center">
  <img src=".github/assets/kstuff-ng-fastrace.svg" alt="kstuff-ng-fastrace - PlayStation 5 payload" width="100%">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/version-1.0-a78bfa?style=for-the-badge&labelColor=171b2b" alt="kstuff-ng-fastrace 1.0">
  <img src="https://img.shields.io/badge/firmware-14.00--14.42-67e8f9?style=for-the-badge&labelColor=171b2b" alt="Firmware 14.00-14.42">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0-c4b5fd?style=for-the-badge&labelColor=171b2b" alt="GPL-3.0 license"></a>
</p>

---

**kstuff-ng-fastrace** is a fork of **[Fenix46/kstuff-ng-14.23](https://github.com/Fenix46/kstuff-ng-14.23)** with faster no-TF FPKG patch installation on PS5 14.23.

The upstream project is a community continuation of **[kstuff-ng](https://github.com/EchoStretch/kstuff-ng)**, built on **[sleirsgoevy's original kstuff](https://github.com/sleirsgoevy/ps4jb-payloads/tree/bd-jb)**. This fork keeps everything from the Fenix46 branch (14.42 support, alias-L2 bootstrap, PS5 and legacy PS4 FPKG launch support) and adds the fast-race changes below.

> Requires an existing exploit and a compatible ELF loader. The payload does not provide the initial exploit.

## What changed in this fork

| Change | Effect |
| :--- | :--- |
| **Event-driven alias-L2 race spin** | The four 14.23 L2 races used to spin for a fixed 8 s each. The spin now stops 300 ms after the A53 coredump event becomes readable (with the 8 s window kept as a cap). 4 races: ~32 s -> ~12 s. |
| **Single initial pre-read** | `L1[1]`, the touched L2 entries and the `GET_MMU` dispatch snapshot are read in one A53 roundtrip instead of three (~2.7 s saved). |
| **Redundant eviction read removed** | The 1.5 MB cache-eviction read after the gate race is no longer needed because the gate write goes through the cacheable `0x79800000` alias (~2.9 s saved). |
| **Combined exec/dispatch readback** | `L2[0x1C9]` and `L2[0x1CC]` are verified together in one `0x28`-byte read instead of two separate reads (~1.5 s saved). |
| **Timing diagnostics** | Kernel log now includes `DIAG RACE`, `DIAG ALIASREAD` and `DIAG INSTALL` lines so install duration can be measured from `/data/kstuff_p3.log` or klog. |

**Result on retail PS5 14.23:** `FPKG patch installed successfully` now takes **~20.2 s** instead of **~51.4 s** (measured from the logs; no retries, readbacks pass).

Example timing lines:

```text
kstuff-ng: DIAG RACE spin_off=0x4044 max_ms=8000 end=grace event_ms=2470 spin_end_ms=2770 events=1
kstuff-ng: DIAG ALIASREAD addr=0x100008 landing=0x11f460 size=0x1f458 result=0 ms=1126
kstuff-ng: DIAG INSTALL result=0 total_ms=20195
```

## Firmware support

| Scope | Status |
| :--- | :--- |
| **PS5 14.23 (no-TF)** | Primary target, verified on retail hardware: FPKG patch installation, PS5 title launch (`PPSA17221`), legacy PS4 FPKG launch (`CUSA16742` app `01.03`). |
| **PS5 14.00 - 14.42** | Build/profile support via the alias-L2 bootstrap and firmware profiles: 14.00, 14.10, 14.20, 14.22, 14.23, 14.40 and 14.42. |
| **Older firmware (1.00 - 13.60)** | Historical upstream kstuff-ng paths remain in the codebase; not verified by this fork. |
| **Consoles** | Retail (tested), DevKit and TestKit code paths are present. |

Supported firmware range for this release: **14.00 - 14.42** (verified on 14.23).

## Build

The GitHub Actions workflow builds everything from source (PS5 Payload SDK master `dfcd88c`, SQLite 3.46.1 for PS5, pinned crypto submodules) and produces `kstuff.elf` plus `kstuff.elf.sha256`.

Local build requires a PS5 Payload SDK at master `dfcd88c` or newer with SQLite installed (see the workflow steps), then:

```sh
git clone --recurse-submodules https://github.com/eymenhuda/kstuff-ng-fastrace.git
cd kstuff-ng-fastrace
make -j"$(nproc)"
```

The output is `kstuff.elf` in the repository root.

## Credits

This repository is a fork of **[Fenix46/kstuff-ng-14.23](https://github.com/Fenix46/kstuff-ng-14.23)**. Thank you to **Fenix46** - on behalf of the whole community - for the 14.23 no-TF work, PS4 FPKG support, 14.40/14.42 support, alias-L2 bootstrap and continued maintenance.

Thanks also to:

- **[sleirsgoevy](https://github.com/sleirsgoevy)** - original kstuff
- **[EchoStretch](https://github.com/EchoStretch)** - kstuff-ng design and maintenance
- **[BreadJS](https://github.com/BreadJS)** - community maintenance and ElNino work
- **[drakmor](https://github.com/drakmor)**, **[Pharaoh2k](https://github.com/Pharaoh2k)**, **[ArkSama](https://github.com/ArkSama)**, **[AsakuraFuuko](https://github.com/AsakuraFuuko)** - core contributors and historical maintainers
- everyone in the PS5 homebrew community who tested and contributed fixes

Fast-race changes in this fork: **eymenhuda**.

Crypto dependencies: [BearSSL](https://www.bearssl.org/) and [Intel ISA-L Crypto](https://github.com/intel/isa-l_crypto).

## License

Licensed under the [GNU General Public License v3.0](LICENSE). Third-party components retain their respective licenses and notices.
