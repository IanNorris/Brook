#include "../../kernel/src/ahci_byte_write.h"
#include "../../kernel/src/ahci_panic_gate.h"
#include "../../kernel/src/ahci_write_plan.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <random>
#include <vector>
using namespace brook;
struct Disk {
    std::vector<uint8_t> data;
    unsigned reads=0,writes=0,failRead=0,failWrite=0;bool partialFailure=false;
    bool read(uint64_t lba,uint32_t count,uint8_t* out) {
        ++reads;if(reads==failRead)return false;
        assert(lba*512+count*512<=data.size());memcpy(out,data.data()+lba*512,count*512);return true;
    }
    bool write(uint64_t lba,uint32_t count,const uint8_t* in) {
        ++writes;if(writes==failWrite){if(partialFailure)data[lba*512]=in[0];return false;}
        assert(lba*512+count*512<=data.size());memcpy(data.data()+lba*512,in,count*512);return true;
    }
};
struct PendingDisk : Disk {
    AhciPanicGate gate;
    bool requestOnRead=false;
    bool read(uint64_t lba,uint32_t count,uint8_t* out) {
        if(gate.PanicPending())return false;
        bool ok=Disk::read(lba,count,out);
        if(requestOnRead)assert(gate.RequestPanic()==AhciPanicGate::Request::Pending);
        return ok;
    }
    bool write(uint64_t lba,uint32_t count,const uint8_t* in) {
        if(gate.PanicPending())return false;
        bool ok=Disk::write(lba,count,in);
        assert(gate.RequestPanic()==AhciPanicGate::Request::Pending);
        return ok;
    }
};
int main() {
    constexpr uint64_t start=100*512, extent=8*512;
    assert(AhciCheckedDataContains(start,extent,start+1082,2));
    assert(!AhciCheckedDataContains(start,extent,start-1,2));
    assert(!AhciCheckedDataContains(start,extent,start+extent-1,2));
    assert(!AhciCheckedDataContains(start+1,extent,start+1082,2));
    assert(!AhciCheckedDataContains(~uint64_t{511},extent,~uint64_t{511},1));
    AhciReadPlan plan{};
    assert(AhciPlanWrite(plan,102,1,256,0x10000,true));
    assert(AhciCheckedDataWritePlan(plan,512,start,extent));
    assert(!AhciCheckedDataWritePlan(plan,1024,start,extent));
    assert(AhciPlanWrite(plan,107,2,256,0x10000,true));
    assert(!AhciCheckedDataWritePlan(plan,1024,start,extent));
    assert(AhciPlanRead(plan,102,1,256,0x10000,true));
    assert(!AhciCheckedDataWritePlan(plan,512,start,extent));
    constexpr uint64_t highLba=(1ull<<40)+100, highStart=highLba*512;
    assert(AhciPlanWrite(plan,highLba+2,1,1ull<<45,0x10000,true));
    assert(AhciCheckedDataWritePlan(plan,512,highStart,extent));
    assert(!AhciCheckedDataWritePlan(plan,512,start,extent));

    Disk d;d.data.resize(256*512);std::vector<uint8_t> oracle=d.data,scratch(65536),in(90000);
    std::mt19937 rnd(4916);
    for(unsigned i=0;i<500;++i) {
        size_t pos=rnd()%oracle.size();size_t len=std::min<size_t>(rnd()%in.size(),oracle.size()-pos);
        for(size_t j=0;j<len;++j)in[j]=uint8_t(rnd());
        assert(AhciByteWrite(d,pos,in.data(),len,256,scratch.data())==int(len));
        std::copy(in.begin(),in.begin()+len,oracle.begin()+pos);assert(d.data==oracle);
    }
    unsigned before=d.writes;
    assert(AhciByteWrite(d,256*512-1,in.data(),2,256,scratch.data())==-22 && d.writes==before);
    assert(AhciByteWrite(d,0,nullptr,1,256,scratch.data())==-22 && d.writes==before);
    d.failRead=d.reads+1;assert(AhciByteWrite(d,1,in.data(),1,256,scratch.data())==-5 && d.writes==before);
    d.failRead=0;d.failWrite=d.writes+2;d.partialFailure=true;
    assert(AhciByteWrite(d,0,in.data(),65536+512,256,scratch.data())==65536);
    assert(d.writes==d.failWrite); // no command after an uncertain write
    { PendingDisk pending;pending.data.resize(256*512);assert(pending.gate.EnterNormal());
      assert(AhciByteWrite(pending,0,in.data(),65536+512,256,scratch.data())==65536);
      assert(pending.writes==1);pending.gate.LeaveNormal();assert(pending.gate.PanicOwned()); }
    { PendingDisk pending;pending.data.resize(256*512);pending.requestOnRead=true;assert(pending.gate.EnterNormal());
      assert(AhciByteWrite(pending,1,in.data(),1,256,scratch.data())==-5);
      assert(pending.reads==1 && pending.writes==0);pending.gate.LeaveNormal();assert(pending.gate.PanicOwned()); }
}
