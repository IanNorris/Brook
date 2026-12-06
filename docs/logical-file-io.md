# Logical file write attribution

Enable the boot feature `logical-file-io=on` and restart into a build that includes it. The default is off. An authorized reader can open `/proc/<tgid>/brook_file_io` for a process-group snapshot. Thread views report the same group counters. A fork starts a new group at zero and exec keeps the existing group counters. The numbers may become unavailable once the group is reaped.

`logical_file_bytes` counts bytes accepted by regular descriptor writes backed by mounted ext2, FAT or tmpfs. `logical_ext2_bytes` is the subtotal across **all** mounted ext2 filesystems, including mount aliases. These are accepted bytes, including a positive short write or a write whose later synchronous flush fails. Counters cover write and positioned/vector variants, and regular-file copies through sendfile and copy_file_range. There is no attribution for mmap dirties or later writeback, metadata changes, device writes, sockets, pipes, memfd or internal kernel producers. No path or file content is recorded.

In a separately reviewed, attended RTX run, take one quiet sample and one during the same Steam activity. Run the sampler on Brook with an operator account that can inspect the target groups.

```sh
python3 /tmp/sample_logical_file_io.py --seconds 5
```

Copy the script to that path through the approved tooling before running it. Add one or more `--pid TGID` arguments for a lighter follow-up of the known process groups. The sampler keeps only paired deltas for one boot ID and the same group incarnation. Groups that start, exit, or become unreadable between samples can escape attribution. It reports the number of unavailable records and unpaired groups. Rates use the time between reads for each group.

Each report retains separately timestamped `/proc/ext2writeback` and `/proc/diskstats` snapshots. Compare the filesystem's queued/drained/error counters and the device deltas over the same window. Device I/O can lag, combine multiple writers' bytes, or include other work. On a multi-ext2 boot the process subtotal cannot assign writes to the system USB or a particular pdrv. Use a dedicated workload on the intended filesystem for a controlled comparison.
