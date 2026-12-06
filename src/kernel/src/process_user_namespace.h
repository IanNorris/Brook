#pragma once
#include "user_namespace.h"
namespace brook {
struct Process;
struct SignalInfo;
bool ProcessCanSignal(Process* sender,Process* target);
// PTRACE_MODE_READ_REALCREDS-style inspection permission (kcmp).
bool ProcessCanPtraceRead(Process* viewer,Process* target);
struct AddressSpaceState;
bool ProcessCanReadAuxv(Process* viewer,Process* target,const AddressSpaceState* image);
// Initial-namespace caller and a peer with matching canonical credentials.
bool ProcessCanInspectPeerRoot(Process* viewer,Process* target);
void ProcessSignalInfoToUser(Process* viewer,SignalInfo* info);
UserNamespace* ProcessUserNamespaceAcquire(Process* process);
// Caller owns the unpublished child or is changing its own single-threaded task.
int ProcessUserNamespaceCreate(Process* task);
int ProcessUserNamespaceJoin(Process* task,UserNamespace* target);
uint32_t ProcessUserNamespaceLimitRead(const UserNamespace* scope);
int ProcessUserNamespaceLimitWrite(UserNamespace* scope, const char* text, uint32_t length);
bool ProcessUserNamespaceLimitCanWrite(const UserNamespace* scope);
bool ProcessCapable(Process* process,UserNamespace* target,unsigned capability);
// Scalar socket metadata only; grants no memory, directory, or FD-open capability.
struct SocketIdentity;
struct VnodeStat;
// 1: copied socket; 0: another FD kind; negative: denied/missing.
int ProcessReadSocketMetadata(Process* viewer,Process* target,uint32_t fd,SocketIdentity* out);
// Capture same-thread-group anonymous descriptor metadata for one stat walk.
// 1: snapshot; 0: unsupported kind; negative: denied/missing.
int ProcessReadAnonymousFdMetadata(Process* viewer,Process* target,uint32_t fd,VnodeStat* out);
uint32_t ProcessReportId(Process* viewer,bool group,uint32_t canonical);
uint32_t ProcessResolveId(Process* actor,bool group,uint32_t visible);
// Canonical IDs remain available through ProcessReadIds for internal checks.
int ProcessReadCapabilities(Process*,UserCapabilityState*);
int ProcessSetCapabilities(Process*,uint64_t effective,uint64_t permitted,uint64_t inheritable);
int ProcessCapabilityControl(Process*,unsigned option,uint64_t argument);
bool ProcessSetgroupsAllowed(Process*);
UserAuthority ProcessUserAuthorityAcquire(Process*); // owns ns ref
int ProcessUserMapWrite(UserNamespace*,const UserAuthority& opened,const char*,uint64_t,bool group,bool setgroups);
uint32_t ProcessUserMapRead(UserNamespace*,UserNamespace* viewer,bool group,bool setgroups,char* out,uint32_t capacity);
}
