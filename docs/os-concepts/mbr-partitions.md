# MBR primary partitions

The master boot record describes up to four primary entries in the first logical sector. Brook's primary-data parser validates the sector signature, then examines the entries in on-disk order. An unused entry contributes nothing. A protective GPT or extended entry defers to the corresponding layout scanner. Ordinary entries must have a recognized boot flag, a nonempty range inside the disk, and no overlap with an admitted range. The protective GPT classifier shares the MBR layout definitions while retaining its own stricter classification rules.

The caller owns both the input sector and the four-record output array. On a later refusal, completed records remain available in the scratch prefix and the untouched suffix retains its original contents. The kernel's caller decides whether a returned count authorizes using the records.

Partition-relative byte I/O computes the physical position without wrapping and clamps the amount to the remaining partition size. Early failures leave both caller outputs alone. A final end-overflow check can fail after the position and amount have been computed. These arithmetic routines operate on initialized synthetic sectors in host tests. Disk access and the live kernel callers remain separate.
