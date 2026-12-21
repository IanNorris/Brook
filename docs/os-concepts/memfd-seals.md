# Anonymous file seals and mapping leases

A memory-backed file has four cumulative seal bits. `F_SEAL_SEAL` prevents further additions, `F_SEAL_SHRINK` forbids reducing its length, `F_SEAL_GROW` forbids extending it, and `F_SEAL_WRITE` refuses writes. Brook admits additions as a single state update after checking descriptor writability, supported flags, the seal-seal bit, and active mapping leases. A first write seal is conservatively delayed while any mapping remains.

The mapping admission decision increments the lease count only on success. Shared mappings of write-sealed files cannot request write access and lose write access from their maximum protection. Shrinking a file with existing mappings remains unsupported until the address-space owners can coordinate invalidation of their borrowed pages. The C++ memfd owner holds the lock around these policy decisions and owns the actual storage and leases.
