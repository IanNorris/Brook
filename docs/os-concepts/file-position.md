# Signed file positions

A Linux `off_t` is signed, but a file position must be nonnegative. Brook limits positions to `INT64_MAX` and applies the signed seek displacement only when both the initial and resulting positions are in that interval. Arithmetic uses checked addition so `INT64_MIN`, negative results, and positive overflow are refused. A refused seek leaves the caller's file position unchanged; the owning file operation decides the base and updates its offset only when the calculation succeeds.
