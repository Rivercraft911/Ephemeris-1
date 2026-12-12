# Faster ground fixes on the Pico

The Pico Plus 2 got its first position **30 seconds earlier** on two rooftop recordings. A timely fifth satellite made the biggest difference to accuracy in Tampere. The third recording shows how quickly a fix can disappear.

## Recorded sky

The RP2350B started cold and took only half-chip signs over USB. Each row compares one run of [the previous firmware](https://github.com/Rivercraft911/Ephemeris-1/commit/56899b2) with one run of [the paired search](https://github.com/Rivercraft911/Ephemeris-1/commit/fc0522c) on the same samples. Times start at the first sample. All six runs delivered status at 5 Hz without gaps or input underruns. The laptop used antenna coordinates only after capture.

| Recording | Four locks, old → new | First position, old → new | Valid positions, old → new | Satellites used in new fixes |
| --- | ---: | ---: | ---: | ---: |
| CTTC, Spain | 26.2 → 2.6 s | 55.2 → 25.2 s | 225 → 375 | 6 |
| Tampere, November 2021 | 15.2 → 6.2 s | None → 29.4 s | 0 → 86 | 4 |
| Tampere, July 2024 | 30.6 → 3.0 s | 65.4 → 35.4 s | 69 → 219 | 5 |

![Satellites used in each fix on three rooftop recordings, plus 3D error over time at Tampere in July 2024](measurements/pico-ground.png)

Zero indicates no position. Grey shading marks the end of a recording. At CTTC the Pico tracked six satellites by 4.6 s. It needed the navigation message before it could use their ranges. The [CTTC recording](real-sky.md) has no surveyed antenna height.

**July.** Across the same 69 timestamps, 3D p95 fell from **73.39 to 6.45 m**, horizontal p95 from 71.81 to 2.92 m and absolute vertical p95 from 15.37 to 6.45 m. The old solution had four satellites and PDOP above 23. The new one used five with PDOP near 4. Across all 219 new positions, including the first 30 seconds, 3D p95 was **13.06 m**. Different satellite sets and longer filter histories both affect this comparison.

**November.** The four-satellite fix lasted from 29.4 to 46.4 s, with 3D p95 of **34.99 m**. Losing PRN 3 broke the fix. Having six tracking locks did not guarantee four usable, consistent ranges. [Antenna references and their limits](height.md#antenna-references)

### Sensitivity to timing

A search that starts a few milliseconds later sees different noise and data bits. Two earlier Pico builds with fewer passes measured 22.40 and 120.68 m 3D p95 in July. The second got stuck with four usable satellites. The final build gives faint signals more opportunities before switching to the longer search.

We also ran both native builds at [nine search budgets per recording](measurements/pico-ground/host.csv), from one work unit every 4 ms to one every 8 ms. These are repeated passes over the same sky. Each error entry is the median of the successful runs' 3D p95 values.

| Recording | Runs with a position, old → new | Median first position | Median 3D p95 |
| --- | ---: | ---: | ---: |
| CTTC | 9 → 9 | 55.2 → 25.2 s | Unknown |
| Tampere 2021 | 5 → 8 | 29.4 → 29.4 s | 19.01 → 24.70 m |
| Tampere 2024 | 9 → 9 | 59.4 → 35.4 s | 19.26 → 10.06 m |
| Espoo 2023 | 9 → 9 | 36.6 → 36.6 s | 12.24 → 11.83 m |

November remains difficult. One timing produced no fix and two exceeded 140 m at p95. The USB viewer flags high PDOP and retains every valid position for scoring.

## What changed

- **Search.** Try four passes at ±6 kHz and one at ±12 kHz, skipping occupied PRNs. A confirmed carrier within 1 kHz of an inner edge opens that side to 12 kHz. If the first pass finds nothing, skip directly to the sensitive four-dwell ±12 kHz search interleaved with single-dwell ±70 kHz surveys. Full searches remain available across the wide band.
- **Pair two 1 ms observations.** For each delay and Doppler, add the squared correlation magnitudes divided by each observation's energy. This preserves the peak across a navigation bit flip. Two spectra per observation cover the even and odd 500 Hz bins in existing storage. With no band extension, 25 bins × 2 observations cost 50 short 1,024-point inverse FFTs per PRN. The previous first pass used 204 transforms of length 4,096. A peak/mean of 7.2 only nominates a candidate. Four fresh observations still have to confirm it.
- **Confirm.** The nine quarter-chip taps cover two chip boundaries. For each sample, accumulate the starting sign and both sign changes. One prefix sum after the dwell restores all nine correlations. On the internal PRN 4 fixture the first lock moved from 4.901 s to 0.549 s with the short search, then 0.441 s with the new confirmation. The latter two took 91 work steps each.
- **Track.** Use 32-bit shifts for adjacent early, prompt and late code words. With eight channels active, both cores pack half of each sign plane, join, then track alternating channels. During search, core 0 keeps the time available for acquisition.

## Measured at 150 MHz

The onboard PIO clock and capture DMA pace repeated, seeded I/Q. The timer around the receiver excludes capture and the independent navigation fixture. Means and p95 cover the last 990 updates. Maxima include startup. Cycle estimates use 150 cycles/µs. Both cores run concurrently.

| Channels | Mean µs, old → new | P95 µs, old → new | Max µs, old → new | New mean elapsed cycles |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 255 → 258 | 258 → 314 | 317 → 319 | 38,700 |
| 4 | 414 → 412 | 418 → 468 | 480 → 477 | 61,800 |
| 6 | 552 → 546 | 558 → 601 | 622 → 617 | 81,900 |
| 8 | 687 → 612 | 694 → 619 | 738 → 661 | 91,800 |

The table uses the first run at each count. All three eight-channel trials averaged 612 µs. All eight final channel records matched the original printed phase, Doppler, sample and complex prompt. With fewer channels the acquisition worker was busier and p95 increased. Three more eight-channel trials added five six-satellite solves each. All 15 passed, the longest combined update took 2,669 µs, and the 32 KiB ring recovered within five epochs with no lost blocks. Peak backlog reached 21,988 bytes.

A second DMA channel handles the 8,184-byte copy out of the ring. On the same tracker build, mean successful read time fell from 34.10 to 16.29 µs. The 70 s internal-clock check spanned a DMA transfer-count reload with zero missed blocks, stalls or timeouts. Separate clock pauses at both logic levels raised discontinuities.

On a 163,680-sample internal pattern, both alternative PIO layouts matched the reference. Preparation per millisecond averaged 369.7 µs for four bit planes and 213.6 µs for two axis streams, against 128.7 µs for packed samples. The packed input stays. [PIO and DMA interface](https://www.raspberrypi.com/documentation/pico-sdk/hardware.html)

The SRAM live image grew from 496,948 to 502,060 bytes in the ELF section totals. The 32 KiB ring alignment absorbed the increase. The flash-boot ground build leaves 3,896 bytes between the end of static allocation and the main SRAM limit. The smallest measured core 0 stack reserve on the profile was 1,948 bytes.

## Orbital replay

The [flight build](motion-average.md#reproduce) ran the same 165 s of simulated 550 km I/Q from a cold start. It delivered **630 consecutive positions at 5 Hz**, first fix at **39.2 s**. Five satellites contributed at first fix, six by 57.2 s, seven by 69.2 s and eight by 99.2 s. The 3D p95 was **0.752 m** over all positions and **0.578 m** from 59.0 s, when the 100-fix average filled. No geometry restart occurred in this run.

In a different start the sixth satellite cut PDOP from about 4.6 to 2.4. For equal, independent range errors, expected squared position error scales with PDOP². The new filter starts fresh if the satellite count rises and PDOP² falls by more than half. The old average kept transporting errors from the weaker solution for another 19.8 s.

![3D error for the same 630 raw Pico positions with and without restarting the orbital average when geometry improved at 63.2 s](measurements/geometry-restart.png)

**Controlled filter test.** A Pico RAM test fed the 630 printed raw positions, velocities, satellite counts and PDOP values from [the difficult run](measurements/pico-ground/paired-orbit.csv.gz) into `MotionAverage::update` at the original sample indices. The laptop scored the [filter outputs](measurements/pico-ground/same-fixes.csv.gz) against the generating trajectory. Across the same 531 timestamps from 59.0 s, including the refill, 3D p95 fell from **1.464 to 0.517 m**. Across all 630 positions it stayed at **1.74 m**. Restarting at 63.2 s cannot correct earlier errors. This example motivated the rule. More independent cold starts are needed to measure how often it helps.

## Reproduce

Use Pico SDK 2.2.0 and Arm GCC 14.2 Rel1. Add `-DPICO_NO_FLASH=ON` in a separate build for SRAM bench runs. The desktop build uses the same receiver flags and `-S .` with `-DEPHEMERIS_COARSE_TRACKING=ON`.

```sh
cmake -S firmware -B build/current/ground -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DEPHEMERIS_GROUND_SEARCH=ON -DEPHEMERIS_COMPACT_SURVEY=ON \
  -DEPHEMERIS_GROUND_TROPOSPHERE=ON -DEPHEMERIS_GROUND_IONOSPHERE=ON \
  -DEPHEMERIS_DOPPLER_POSITION=ON -DEPHEMERIS_VELOCITY_FIT=ON
cmake --build build/current/ground --target ephemeris_pico ephemeris_profile ephemeris_clocked_replay
python3 tools/plot_results.py --out build/current/plots
python3 tests/independent_orbit.py --score-smoothing docs/software/measurements/pico-ground/same-fixes.csv.gz \
  --seconds 165 --window-fixes 100 --geometry-restart
```

[Live check](ground.md) · [Bench commands](../../firmware/README.md) · [Raw status files](measurements/pico-ground/) · [Input hashes, timings and scores](measurements/pico-ground.json)
