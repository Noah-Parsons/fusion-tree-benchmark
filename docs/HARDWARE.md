# Cross-hardware replication

For the *Information Systems* revision (comment 1: "a variety of hardware
architectures including ARM, AMD, and different Intel chips").

Every machine runs the same script, `scripts/hw_campaign.sh`, which:

1. records the machine (CPU, memory, compiler, frequency governor, and on a
   Raspberry Pi its temperature and throttling flags) in `machine.txt`;
2. builds the project and runs the full differential test suite, and **refuses
   to time anything if a single check fails**;
3. runs three groups of structures, in throughput and latency mode, in three
   sessions with fixed seeds, 15 repetitions each, pinned to one core:

   | group | structures | keys | reference |
   |---|---|---|---|
   | AF | sorted_array, btree8_bl_a64, fusion8, fusion8_bf, fusion8_c, fusion16_w | uniform | btree8_bl_a64 |
   | AB | sorted_array, btree8_bl_a64, btree8, btree8_bl, btree8_a64, btree16_bl_a64 | uniform | btree8_bl_a64 |
   | B  | sorted_array, btree8_bl, splus8, splus16, clusterjump, rs18_e16, pgm16, spline32 | uniform, clustered, nested | the faster S+ tree |

4. writes everything to `results/hw/<label>/`.

The seeds are those of the paper's campaigns (`results/final_v3`,
`results/nested`), so every machine is given **exactly the same keys and
queries** as the Legion was, and must return the same checksums. This was
checked before release: an x86 build and an ARM build (run under emulation)
both reproduce the Legion's checksums cell for cell.

The largest size is chosen from each machine's free memory (an 8 GB machine
reaches about 2^23 for groups AF and AB and 2^25 for group B). Group A was one
run of ten structures in the paper; it is split in two here only to fit in
8 GB, and both halves carry the reference, so every ratio is still measured
within one run.

**Do a quick run first on every machine** (`QUICK=1`, a few minutes). It
checks that everything builds, passes its tests and runs. Its results are not
for the paper and the summary ignores them.

---

## 0. Once, on the Legion: put the changes in the repository

```
cd fusion-tree-benchmark
git apply --index hardware-revision.patch
# if it complains about whitespace, use: git apply --index --ignore-whitespace hardware-revision.patch
git status            # check what changed
make test             # still passes on the Legion
git add -A
git commit -m "Cross-hardware campaign: ARM build via SIMDe, hw_campaign.sh, hw_summary.py, GitHub workflow"
git push
```

On x86 the build flags and the code paths are unchanged; `make test` should
report `failures=0` exactly as before.

## 1. Raspberry Pi 5 (and Pi 4): ARM

1. Check the operating system is 64-bit:
   ```
   uname -m
   ```
   It must print `aarch64`. If it prints `armv7l`, flash 64-bit Raspberry Pi OS first.
2. Install the tools:
   ```
   sudo apt update
   sudo apt install -y git build-essential libsimde-dev python3
   ```
3. Fix the clock speed for the run (this resets at reboot):
   ```
   echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
   ```
4. Get the code:
   ```
   git clone https://github.com/Noah-Parsons/fusion-tree-benchmark
   cd fusion-tree-benchmark
   ```
5. Quick run, then the full campaign:
   ```
   QUICK=1 bash scripts/hw_campaign.sh pi5
   bash scripts/hw_campaign.sh pi5
   ```
   (On the Pi 4, use the label `pi4`.) The Pi must have its cooler on; at the
   end, `campaign.log` shows `throttled=0x0` if it never slowed down. Any other
   value means it throttled, and the run should be repeated with better cooling.
   You can start it over SSH and leave it; nothing needs the desktop.
6. Copy `results/hw/pi5/` to the Legion (a USB stick, or from the Legion:
   `scp -r <user>@<pi-address>:fusion-tree-benchmark/results/hw/pi5 results/hw/`).

What is different on ARM, and must be said in the paper: there is no PEXT, so
the fusion nodes use the loop sketch (the paper's `bench-loop` configuration),
and the AVX2 intrinsics are supplied by SIMDe, which translates each one into
NEON instructions. The algorithms are identical; a hand-written NEON version
could be faster. `bench_pred` prints `sketch=loop simd=simde` on ARM and
`sketch=pext simd=avx2` on x86, and that line is in every `campaign.log`.

## 1b. Raspberry Pi Model B+: 32-bit ARM (ARMv6)

The original Pi 1 (ARM1176JZF-S, 700 MHz, one core, 512 MB) cannot run a 64-bit
system, so it needs **Raspberry Pi OS Lite (32-bit)**. In Raspberry Pi Imager,
choose the device "Raspberry Pi 1" and that image; set a user name and turn on SSH.
The B+ has no Wi-Fi, so connect it by Ethernet (or use a screen and keyboard).

What differs on this machine, and must be said if its results are reported:

- **No 128-bit integers.** GCC offers `__int128` only on 64-bit targets. PGM-index
  uses it for exact slope arithmetic, so on 32-bit targets it uses
  `third_party/PGM-index/include/pgm/int128_compat.hpp`, an exact software
  128-bit type. PGM's position estimate is also evaluated in 64 bits and then
  saturated, since converting an out-of-range `double` straight to a 32-bit
  `size_t` is undefined. Both changes apply only where `__int128` is missing or
  `size_t` is 32 bits; 64-bit builds compile exactly the code they did before.
- **No vector unit that SIMDe can use.** The ARM1176 has no NEON, so SIMDe supplies
  the AVX2 intrinsics in plain C. The fusion nodes use the loop sketch, as on all ARM.
- **64-bit keys on a 32-bit processor.** Every key comparison takes two registers.
- **Smaller sizes.** With 512 MB the script chooses about 2^19 for groups AF and AB
  and 2^21 for group B.

Compiling `bench_pred` needs about 700 MB, more than the B+ has, so add a
temporary swap file before the run and remove it afterwards.

1. Check the system, install the tools and add the swap file:
   ```
   uname -m                      # must print armv6l
   sudo apt update
   sudo apt install -y git build-essential libsimde-dev python3
   sudo fallocate -l 1G /swapfile.build
   sudo chmod 600 /swapfile.build
   sudo mkswap /swapfile.build
   sudo swapon /swapfile.build
   echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
   ```
2. Get the code and run the campaign (skip the quick run here: building alone
   takes a long time on this machine, and the campaign stops by itself if a test fails):
   ```
   git clone https://github.com/Noah-Parsons/fusion-tree-benchmark
   cd fusion-tree-benchmark
   nohup bash scripts/hw_campaign.sh bplus > run.out 2>&1 &
   tail -f results/hw/bplus/campaign.log
   ```
3. Afterwards, remove the swap file:
   ```
   sudo swapoff /swapfile.build
   sudo rm /swapfile.build
   ```

## 2. Haswell tower (i5-4670K): older Intel, no drive needed

The tower has no SSD, so run it from a **live USB**. Nothing is installed on
the machine, but **everything is lost at shutdown**, so step 6 matters.

1. On the Legion, download the Ubuntu 24.04 Desktop ISO from ubuntu.com and
   write it to a spare stick of 8 GB or more with Rufus (not the FreeDOS stick).
2. Plug in Ethernet, boot the tower from the stick (F11 opens the MSI boot
   menu), and choose **Try Ubuntu**.
3. Open a terminal:
   ```
   sudo apt update
   sudo apt install -y git build-essential python3
   echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
   git clone https://github.com/Noah-Parsons/fusion-tree-benchmark
   cd fusion-tree-benchmark
   ```
4. `QUICK=1 bash scripts/hw_campaign.sh haswell`
5. `bash scripts/hw_campaign.sh haswell`
6. **Before shutting down**, copy `results/hw/haswell/` to another USB stick.

Haswell has AVX2 and BMI2, so this is the full native build.

## 3. HP Pavilion x360 (Tiger Lake): a third Intel generation

On whichever Linux it has. Keep it **plugged in** for the whole run (on
battery it slows down).

- Arch: `sudo pacman -S --needed git base-devel python`
- Parrot (Debian-based): `sudo apt install -y git build-essential python3`

Then:
```
echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
git clone https://github.com/Noah-Parsons/fusion-tree-benchmark
cd fusion-tree-benchmark
QUICK=1 bash scripts/hw_campaign.sh tigerlake
bash scripts/hw_campaign.sh tigerlake
```
If the build stops at the link step with a message about `-static` or a missing
`libstdc++.a`, add `STATIC=0` before the command (`STATIC=0 bash scripts/hw_campaign.sh tigerlake`).

## 4. AMD (and a second ARM): GitHub Actions

1. After the push in step 0, open the repository on GitHub → **Actions** →
   **hardware** → **Run workflow**. Tick *quick* the first time.
2. Two jobs start: `x64` (usually an AMD EPYC) and `arm64` (an ARM server core).
   If the x64 job stops with "This runner is GenuineIntel, not AMD", run the
   workflow again; you are given a different machine each time.
3. When the quick run works, run it again with *quick* unticked.
4. On the finished run's page, download the artifacts `hw-gha-x64-amd` and
   `hw-gha-arm64` (they expire after 90 days) and unzip them into `results/hw/`,
   so that you have `results/hw/gha-x64-amd/` and `results/hw/gha-arm64/`.

These are shared cloud virtual machines: no control over turbo or other
tenants, no hardware counters. Report them as **ratios measured within a run**,
not as absolute times, and say that they come from cloud VMs. `machine.txt`
records the exact CPU model; note its generation (Zen 2 and earlier have a slow,
microcoded PEXT; Zen 3 and later do not), because the fusion sketch depends on it.

## 5. The summary

With all the folders in `results/hw/`, on any machine with Python 3:
```
python3 analysis/hw_summary.py
```
It writes `results/hw/summary.md` and `results/hw/summary.csv`. The paper's own
Legion campaign is included automatically as `legion-native`. The tables give,
per machine, each structure's time relative to the reference, at 2^20 and at
the machine's largest size, with `all`/`none`/`mixed` for whether it was faster
than the reference in all three sessions — the paper's claim rule. The summary
also checks that every machine returned the same checksums; if any disagree, it
says so at the top, and nothing should be reported until that is explained.
