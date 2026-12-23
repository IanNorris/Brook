#include <cassert>
#include <cstdint>
#include <string>
#include <vector>
#include "debug_job_wire.h"

int main() {
    std::vector<uint8_t> bytes{'B','J','0','1',0xe8,3,0,0,2,0,0,0,1,0,0,0};
    for (const std::string value:{"/bin/test","quotes ' \" ; $()\n","/data/home","CUSTOM=hello\nworld"}) {
        bytes.insert(bytes.end(),value.begin(),value.end());bytes.push_back(0);
    }
    brook::DebugJobRequest request{};
    assert(brook::DebugJobDecode(bytes.data(),bytes.size(),&request));
    assert(request.uid==1000 && request.argc==2 && request.envc==1 && request.taskLimit==0);
    assert(std::string(request.argv[1])=="quotes ' \" ; $()\n");
    assert(std::string(request.cwd)=="/data/home");
    assert(std::string(request.env[0])=="CUSTOM=hello\nworld");
    for (uint32_t size=0;size<bytes.size();++size)
        assert(!brook::DebugJobDecode(bytes.data(),size,&request));
    auto malformed=bytes;malformed.push_back(0);
    assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    for (uint32_t at:{0u,4u,8u,12u,16u}) {
        malformed=bytes;malformed[at]=255;
        assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    }
    malformed=bytes;
    malformed[malformed.size()-std::string("CUSTOM=hello\nworld").size()-1]='=';
    assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    auto bounded=bytes;bounded[3]='2';bounded.insert(bounded.begin()+16,{0,1,0,0});
    assert(brook::DebugJobDecode(bounded.data(),bounded.size(),&request)&&request.taskLimit==256);
    for(uint32_t size=0;size<bounded.size();++size)
        assert(!brook::DebugJobDecode(bounded.data(),size,&request));
    malformed=bounded;malformed[17]=0;assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    malformed=bounded;malformed[17]=4;assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    malformed=bounded;malformed.push_back(0);assert(!brook::DebugJobDecode(malformed.data(),malformed.size(),&request));
    // The facade's own refusals, moved here from the parity compare (the C++ original is gone):
    // null inputs are refused, and a refused request leaves *out as it found it (D1).
    assert(!brook::DebugJobDecode(nullptr,0,&request));
    assert(!brook::DebugJobDecode(nullptr,brook::DebugJobMaxRequest,&request));
    assert(!brook::DebugJobDecode(bytes.data(),uint32_t(bytes.size()),nullptr));
    static const char Sentinel[]="sentinel";
    brook::DebugJobRequest refused{};
    refused.uid=refused.argc=refused.envc=refused.taskLimit=0xa5a5a5a5u;
    for (auto& value:refused.argv) value=Sentinel;
    for (auto& value:refused.env) value=Sentinel;
    refused.cwd=Sentinel;
    assert(!brook::DebugJobDecode(bytes.data(),5,&refused));
    assert(refused.uid==0xa5a5a5a5u && refused.argc==0xa5a5a5a5u && refused.envc==0xa5a5a5a5u && refused.taskLimit==0xa5a5a5a5u);
    assert(refused.argv[0]==Sentinel && refused.argv[63]==Sentinel && refused.env[0]==Sentinel && refused.cwd==Sentinel);
}
