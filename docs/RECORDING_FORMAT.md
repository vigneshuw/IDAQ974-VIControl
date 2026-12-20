# V/I recording format

The recorder writes a single headerless binary file per session. A **scan** (called a frame in the public counters and the ZeroMQ protocol) contains one value for each configured channel, in increasing channel order. Each value is an IEEE 754 binary64 in little-endian order on the supported Edge PC.

```text
scan 0: CH0 CH1 CH2 CH3 CH4 CH5 CH6 CH7
scan 1: CH0 CH1 CH2 CH3 CH4 CH5 CH6 CH7
...
```

The first channel may differ from CH0 when `startChannel` changes. Each scan takes `channelCount × 8` bytes. At 8 channels and 10,000 scans/s the sustained payload is 640,000 bytes/s. A finalized, successful recording has exactly `framesLogged() × channelCount × 8` bytes. The recorder assembles scans across SDK read boundaries and counts any discarded incomplete tail values at stop.

## Metadata to keep with the file

Save the first channel, channel count, sample rate, sensor mapping, calibration, complete scan count, data-loss counts, and session outcome alongside the binary. The file carries no header, hardware timestamp, or clock origin. Nominal relative time is `scan_index / sample_rate_hz`, starting at zero. A triggered filename timestamps host arming. Applications such as AcquisitionController write their own run manifest beside `vi.bin`. [Controller recording and analysis](../../AcquisitionController/docs/RECORDING_AND_ANALYSIS.md)

The values are DAQNavi-scaled input voltages. The Smart Melting monitor pairs CH0–CH3 (electrode voltage) with CH4–CH7 (electrode current). Its example calibration multiplies the input voltage by 8 for arc voltage and 75 for arc current. For other rigs, use the calibration for the sensors and wiring used in that run. [Example monitor mapping](../tests/vi_monitor_config.json)

## Verify or export a recording

Run from the library root, substituting the settings saved with the run:

```sh
python3 tests/parse_daq_data.py /path/to/vi.bin \
  --start-channel 0 --channels 8 --sample-rate 10000 \
  --strict-frames --summary-only
```

For CSV, replace `--summary-only` with `--output /path/to/vi.csv`. The parser uses only Python's standard library. By default it warns and ignores trailing values that cannot form a complete scan in an older recording. `--strict-frames` rejects that tail. A file ending partway through a double is always rejected. Check file size against the final session count and inspect the loss counters. A file of the expected size can still contain discontinuities if the hardware reported overruns.
