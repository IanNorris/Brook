# IPC arithmetic cores

## POSIX message queue order

The queue owns up to ten payload slots. The order table contains only each queued message's length, priority and payload slot index. Insertions choose the lowest unused slot and shift table entries toward the tail until the priority order is restored. Equal priorities retain insertion order. Removal takes the first entry and shifts the remaining active entries down without clearing the inactive tail. The kernel's queue lock continues to serialize payload and order changes.

## System V semaphore preview

A `semop` transaction acts on an entire set of semaphore values. Brook previews the requested sequence in caller-owned scratch, leaving the original set and undo ledger unchanged. The preview first checks every semaphore index, then copies the current values and undo adjustments, then evaluates operations in order. A blocked operation either requests a wait or returns the nonblocking error. Only a complete successful preview is eligible for commit by the owning service. The service retains responsibility for permissions, locking, wait registration and the undo group's lifetime.

Rust evaluates the wake hint, the initial value admission and each scalar operation through three value-only calls. The facade performs the complete index pass before copying any data. It initializes scratch in order, then publishes a value and (when requested) an undo adjustment only for an admitted operation. This preserves the partially copied or partially evaluated scratch prefix on refusal, while the original arrays remain owned and unchanged by the service.
