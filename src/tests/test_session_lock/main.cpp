#include "session_lock_policy.h"
#include <cassert>
#include <cstring>
#include <vector>

int main()
{
    // Argon2id v19 from the reference libargon2 with 64 MiB, 3 passes, 1 lane.
    brook::LockRecord record{
        {'B','R','K','L','C','K',1,0},
        {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15},
        {0x27,0xec,0x7c,0x10,0x3d,0x07,0x17,0x94,0x93,0x15,0xea,0x2d,0x59,0xd1,0x1c,0xa2,
         0x1c,0x0e,0x8a,0xd9,0xe7,0x65,0x14,0x93,0xe0,0xe6,0x2f,0x15,0x98,0x67,0xf5,0x9a},
    };
    const uint8_t password[]="brook local test";
    std::vector<uint64_t> work(brook::LockWorkKiB*128u);
    assert(brook::LockRecordValid(record));
    assert(brook::LockVerifyPassword(record,password,sizeof(password)-1,work.data()));
    assert(!brook::LockVerifyPassword(record,password,sizeof(password)-2,work.data()));
    assert(!brook::LockVerifyPassword(record,password,0,work.data()));
    assert(!brook::LockVerifyPassword(record,password,brook::LockPasswordMax+1,work.data()));
    record.magic[6]=0;
    assert(!brook::LockRecordValid(record));
    assert(!brook::LockVerifyPassword(record,password,sizeof(password)-1,work.data()));
    record.magic[6]=1;
    memset(record.salt,0,sizeof(record.salt));
    assert(!brook::LockRecordValid(record));

    brook::LockRetry retry;
    assert(retry.Ready(0));
    retry.Failed(42);
    assert(!retry.Ready(1041) && retry.Ready(1042));
    retry.Failed(1042);
    assert(!retry.Ready(3041) && retry.Ready(3042));
    for (unsigned i=0;i<20;++i) retry.Failed(5000);
    assert(!retry.Ready(36999) && retry.Ready(37000));
}
