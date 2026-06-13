# kgstat Manual

## NAME

`kgstat` — interactive per-disk I/O statistics monitor for illumos and OmniOS.

## SYNOPSIS

```sh
kgstat [-a] [-z] [-f regex] [-I interval[s|ms|us]]
```

## DESCRIPTION

`kgstat` is an interactive terminal-based disk I/O monitoring tool for illumos and OmniOS systems. It is inspired by FreeBSD `gstat(8)` and uses the illumos `libkstat` interface to read per-disk kernel statistics.

The program displays live I/O activity for physical disk devices using `kstat_io_t` entries from the `"disk"` class. It focuses on raw physical devices such as `sd`, `blkdev`, and `cmdk` instances, while ignoring per-partition kstats such as `sd0,a`.

The interface is curses-based and updates continuously at the configured interval. It shows read and write operations per second, read and write bandwidth in gigabits per second, disk busy percentage, average active queue depth, average wait queue length, service latency, queue wait latency, and a colored live busy bar.

Bandwidth is displayed in Gbit/s to make the values easier to compare with common disk link speeds such as SATA 6 Gb/s, SAS 12 Gb/s, and NVMe lane speeds.

## VERSION

```text
0.1 — 2026-06-12
```

## AUTHOR

```text
Josias L.G
josiaslg@bsd.com.br
```

## LICENSE

`kgstat` is released under the BSD License.

When distributing the program, include the BSD License text together with the source code, usually in a `LICENSE` file or in the source header.

## REQUIREMENTS

`kgstat` is intended for illumos-based systems, including OmniOS.

It requires access to the following system interfaces and libraries:

```text
libkstat
curses
/etc/path_to_inst
/dev/dsk
```

The tool reads kernel I/O statistics through `kstat_open()`, `kstat_chain_update()`, and `kstat_read()`.

## BUILDING AND INSTALLING ON OMNIOS

Update the package repository metadata:

```sh
pkg update
```

Install the compiler and system headers:

```sh
pkg install developer/gcc14 system/header
```

Compile the program:

```sh
gcc -O2 -o kgstat kgstat.c -lkstat -lcurses
```

Install the binary system-wide:

```sh
cp kgstat /usr/bin/
```

After installation, run it with:

```sh
kgstat
```

## OPTIONS

### `-a`

Start in active-only mode.

When this option is enabled, idle disks are hidden. A disk is considered idle when it has no operations and its busy percentage is below the display threshold.

This mode is useful on systems with many disks where only active devices should be shown.

Example:

```sh
kgstat -a
```

### `-z`

Start with ZFS pool aggregate rows hidden.

By default, `kgstat` shows ZFS pool aggregate kstats when available. Using `-z` hides rows where the kstat module is `zfs`.

Example:

```sh
kgstat -z
```

### `-f regex`

Start with a regular expression filter applied to device names.

The filter is matched against both the kernel device name, such as `sd0`, and the resolved disk name, such as `c0t0d0`.

Example:

```sh
kgstat -f 'c0t[0-3]d0'
```

Another example:

```sh
kgstat -f 'sd[0-9]+'
```

### `-I interval`

Set the refresh interval.

The interval may be provided in seconds, milliseconds, or microseconds. Supported suffixes are:

```text
s   seconds
ms  milliseconds
us  microseconds
```

If no suffix is provided, the value is interpreted as microseconds.

Examples:

```sh
kgstat -I 1s
kgstat -I 500ms
kgstat -I 250000us
```

The default interval is:

```text
1 second
```

The maximum interval is limited to 60 seconds.

## INTERACTIVE KEYS

While `kgstat` is running, the following keys are available:

```text
q     Quit
<     Halve the refresh interval
>     Double the refresh interval
a     Toggle active-only mode
z     Toggle ZFS pool aggregate rows
f     Set a regular expression filter
F     Clear the current filter
```

The minimum refresh interval when using the interactive `<` key is 100 ms.

The maximum refresh interval is 60 seconds.

## DISPLAY COLUMNS

### `device`

The displayed disk name.

When possible, `kgstat` resolves the kstat device name, such as `sd0`, to the corresponding `/dev/dsk` name, such as `c0t0d0`.

This mapping is built by correlating `/etc/path_to_inst` with symbolic links found in `/dev/dsk`.

If the resolved name cannot be found, the original kstat name is displayed.

### `r/s`

Read operations per second.

This value is calculated from the change in the `reads` counter over the sampling interval.

### `w/s`

Write operations per second.

This value is calculated from the change in the `writes` counter over the sampling interval.

### `rGb/s`

Read bandwidth in gigabits per second.

This value is calculated from the change in the `nread` byte counter, converted to gigabits, and divided by the sampling interval.

### `wGb/s`

Write bandwidth in gigabits per second.

This value is calculated from the change in the `nwritten` byte counter, converted to gigabits, and divided by the sampling interval.

### `actv`

Average number of operations actively being serviced by the device.

This is calculated using the delta of `rlentime` over the delta of `snaptime`.

### `qlen`

Average number of operations waiting in the queue.

This is calculated using the delta of `wlentime` over the delta of `snaptime`.

### `wsvc_ms`

Average queue wait latency in milliseconds.

This represents the average time operations spent waiting before being serviced.

### `asvc_ms`

Average service latency in milliseconds.

This represents the average time operations spent being actively serviced.

### `%busy`

Device busy percentage.

This value is calculated from the delta of `rtime` over the delta of `snaptime`.

The value is capped visually at 100%.

### Busy Bar

The final column shows a live 0–100% busy bar.

The bar changes color according to load:

```text
Green    0% to 50%
Magenta  above 50% to 80%
Red      above 80%
```

## METRIC FORMULAS

`kgstat` uses the same basic kstat I/O timing model used by tools such as `iostat -xn`.

The main formulas are:

```text
busy%  = delta(rtime)    / delta(snaptime) * 100
actv   = delta(rlentime) / delta(snaptime)
queue  = delta(wlentime) / delta(snaptime)
asvc_t = delta(rlentime) / delta(ops)
wsvc_t = delta(wlentime) / delta(ops)
```

Latency values are converted from nanoseconds to milliseconds.

The operation count used for latency calculation is:

```text
ops = delta(reads) + delta(writes)
```

When there are no operations during the interval, service and wait latency are displayed as zero.

## DEVICE NAME RESOLUTION

`kgstat` attempts to present disk names in the familiar `cXtYdZ` format used by `/dev/dsk`.

The program performs name resolution in two steps.

First, it reads `/etc/path_to_inst` to map physical device paths to driver instance names, such as `sd0`.

Second, it scans `/dev/dsk`, reads disk symlinks, strips slice or partition suffixes such as `s2` or `p0`, and correlates the resulting physical paths with the entries found in `/etc/path_to_inst`.

This allows `kgstat` to display names similar to those shown by `iostat -n`.

If a mapping cannot be found, the original kstat name is used.

## ZFS POOL ROWS

By default, `kgstat` displays ZFS pool aggregate rows when they are present in kstat.

These rows are identified by the kstat module name `zfs`.

Use `-z` at startup or press `z` during execution to hide or show these rows.

## FILTERING

The filter uses extended regular expressions.

A filter matches if it applies to either the raw kstat name or the resolved disk name.

For example, the following command displays only devices matching `c0t0d0`:

```sh
kgstat -f 'c0t0d0'
```

The following command displays disks from `sd10` to `sd19`:

```sh
kgstat -f 'sd1[0-9]'
```

During execution, press `f` to enter a new filter.

Press `F` to clear the active filter.

## TERMINAL SIZE

`kgstat` requires a terminal width of at least 95 columns.

If the terminal is narrower than this, the program displays a warning and continues accepting keyboard input, including `q` to quit.

## SIGNAL HANDLING

The program handles the following signals:

```text
SIGINT
SIGTERM
SIGHUP
```

When one of these signals is received, `kgstat` exits cleanly and restores the terminal state through `endwin()`.

## LIMITATIONS

`kgstat` depends on `kstat_io_t`, which does not provide separate read and write latency counters.

For this reason, `asvc_ms` and `wsvc_ms` are combined latency metrics across both read and write operations.

Per-direction latency on illumos requires deeper tracing, such as DTrace with the `io` provider.

The tool also depends on `/etc/path_to_inst` and `/dev/dsk` for friendly disk name resolution. If those mappings are incomplete, unavailable, or not applicable to a given device, `kgstat` falls back to the raw kstat device name.

## EXAMPLES

Run with the default 1 second interval:

```sh
kgstat
```

Run with active-only mode enabled:

```sh
kgstat -a
```

Run with ZFS pool aggregate rows hidden:

```sh
kgstat -z
```

Refresh every 500 milliseconds:

```sh
kgstat -I 500ms
```

Show only devices matching a regular expression:

```sh
kgstat -f 'c0t[0-3]d0'
```

Run with active-only mode, no ZFS pool rows, and a 2 second interval:

```sh
kgstat -a -z -I 2s
```

## EXIT STATUS

`kgstat` exits with status `0` on normal termination.

Invalid command-line arguments cause the program to exit with an error.

Failures in critical system calls such as `kstat_open()` or `kstat_chain_update()` also cause the program to exit with an error message.

## SEE ALSO

```text
iostat(1M)
kstat(1M)
kstat(3KSTAT)
curses(3CURSES)
dtrace(1M)
gstat(8)
```
