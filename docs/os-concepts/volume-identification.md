# Volume identification and removable-volume policy

The automounter examines an initialized snapshot of the first sectors of a volume to identify its filesystem and extract an optional FAT or ext label and filesystem identifier. The family probes have a fixed precedence when more than one signature is present. FAT root-directory geometry is reported in 512-byte units. The caller can use that information for a separate read of the directory, where a volume-label entry may replace the label from the boot record.

The read/write decision uses filesystem support, existing write restrictions, the parent disk's classification, opt-outs and allowlisting. The rules retain their original order. The seal planner describes the complement of an ordered set of writable ranges within the parent disk. Invalid or excessive range sets are rejected so the existing caller can retain its read-only behavior.

The Rust helpers work on initialized snapshots and value representations. They return filesystem identifiers, fixed-size text and static-reason codes; the C++ facade owns the text pointers and name-existence callback. The large seal range array uses the existing exclusive output buffer loan. No disk access or live mount-policy caller is part of this port or its synthetic host tests.
