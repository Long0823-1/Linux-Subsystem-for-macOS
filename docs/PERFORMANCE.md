# Performance

These example measurements were recorded **upstream (WSM) on Windows 11**
with the runtime stored on an SSD. They are historical upstream
reference only, **not** LSM-on-Linux benchmarks, and must not be quoted
as Linux performance. No equivalent LSM/Arch Linux measurement set has
been recorded yet. Performance varies with the host system, storage,
workload and configuration.

| Measurement | Example result |
| --- | --- |
| Cold boot to ready | 47–49 seconds |
| Resume from idle and open an app | Around 2.5 seconds |
| Warm app launch to first paint | Around 1.4–2.4 seconds |
| Compacted runtime disk | 18.7 GB |
| Keystroke to pixel | Approximately 46 ms median in one test |

The runtime can pause after inactivity. SSD storage is recommended, especially for startup and app launches.
