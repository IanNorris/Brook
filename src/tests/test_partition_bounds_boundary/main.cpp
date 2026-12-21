#include <cstdio>
#include <cstring>
#include "rust_facade/MbrPartitions.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed: %s\n",#condition); return 1; } } while (false)

int main() {
    using namespace brook;
    uint8_t sector[512]{};
    MbrPartition parts[4];
    for (auto& p : parts) p={99,88};
    auto* output=reinterpret_cast<uint8_t*>(parts);
    CHECK(brook_rust_storage_mbr_partitions({sector,sizeof(sector)-1},100,{output,sizeof(parts)})==0);
    CHECK(brook_rust_storage_mbr_partitions({sector,sizeof(sector)},100,{output,sizeof(parts)-1})==0);
    for (const auto& p : parts) CHECK(p.first==99 && p.count==88);

    sector[510]=0x55; sector[511]=0xaa;
    sector[446+4]=0x83; sector[446+8]=1; sector[446+12]=10;
    sector[462+4]=0x83; sector[462+8]=11; sector[462+12]=10;
    CHECK(brook::rust_facade::MbrPartitions(sector,21,parts)==2);
    CHECK(parts[0].first==1 && parts[0].count==10);
    CHECK(parts[1].first==11 && parts[1].count==10);
    CHECK(parts[2].first==99 && parts[2].count==88);

    // Later ordinary refusal preserves only the completed prefix.
    parts[0]=parts[1]={99,88};
    sector[462+4]=0xee;
    CHECK(brook::rust_facade::MbrPartitions(sector,21,parts)==0);
    CHECK(parts[0].first==1 && parts[0].count==10);
    CHECK(parts[1].first==99 && parts[1].count==88);
    parts[0]=parts[1]={99,88};
    sector[462+4]=0x83; sector[462]=1;
    CHECK(brook::rust_facade::MbrPartitions(sector,21,parts)==-1);
    CHECK(parts[0].first==1 && parts[0].count==10);
    CHECK(parts[1].first==99 && parts[1].count==88);

    uint64_t physical=99,amount=88;
    CHECK(!brook::rust_facade::PartitionIoSpan(1,10,11,0,physical,amount));
    CHECK(physical==99 && amount==88);
    CHECK(!brook::rust_facade::PartitionIoSpan(UINT64_MAX-10,100,0,11,physical,amount));
    CHECK(physical==UINT64_MAX-10 && amount==11);
    CHECK(brook::rust_facade::PartitionIoSpan(UINT64_MAX-10,100,0,11,physical,physical));
    CHECK(physical==11);
    std::puts("test_partition_bounds_boundary: ok");
    return 0;
}
