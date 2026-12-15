#pragma once
#include <stdint.h>

namespace brook {

enum class AcpiS5Result { Absent, Found, Unsupported };

namespace acpi_s5 {

constexpr uint8_t ZeroOp = 0x00;
constexpr uint8_t OneOp = 0x01;
constexpr uint8_t AliasOp = 0x06;
constexpr uint8_t NameOp = 0x08;
constexpr uint8_t BytePrefix = 0x0a;
constexpr uint8_t WordPrefix = 0x0b;
constexpr uint8_t DWordPrefix = 0x0c;
constexpr uint8_t StringPrefix = 0x0d;
constexpr uint8_t QWordPrefix = 0x0e;
constexpr uint8_t ScopeOp = 0x10;
constexpr uint8_t BufferOp = 0x11;
constexpr uint8_t PackageOp = 0x12;
constexpr uint8_t VarPackageOp = 0x13;
constexpr uint8_t MethodOp = 0x14;
constexpr uint8_t ExternalOp = 0x15;
constexpr uint8_t DualNamePrefix = 0x2e;
constexpr uint8_t MultiNamePrefix = 0x2f;
constexpr uint8_t ExtOpPrefix = 0x5b;
constexpr uint8_t RootChar = 0x5c;
constexpr uint8_t ParentPrefixChar = 0x5e;
constexpr uint8_t AddOp = 0x72;
constexpr uint8_t NoopOp = 0xa3;
constexpr uint8_t OnesOp = 0xff;
constexpr uint8_t NullName = 0x00;

constexpr uint8_t MutexOp = 0x01;
constexpr uint8_t EventOp = 0x02;
constexpr uint8_t OperationRegionOp = 0x80;
constexpr uint8_t FieldOp = 0x81;
constexpr uint8_t DeviceOp = 0x82;
constexpr uint8_t ProcessorOp = 0x83;
constexpr uint8_t PowerResourceOp = 0x84;
constexpr uint8_t ThermalZoneOp = 0x85;
constexpr uint8_t IndexFieldOp = 0x86;
constexpr uint8_t BankFieldOp = 0x87;

constexpr uint8_t ReservedField = 0;
constexpr uint8_t AccessField = 1;
constexpr uint8_t ConnectField = 2;
constexpr uint8_t ExtendedAccessField = 3;
constexpr unsigned AccessFieldBytes = 3;
constexpr unsigned ExtendedAccessFieldBytes = 4;
constexpr unsigned ProcessorFixedBytes = 6; // ProcID, PblkAddr, PblkLen.
constexpr unsigned PowerResourceFixedBytes = 3; // SystemLevel, ResourceOrder.
constexpr unsigned ExternalTypeBytes = 2; // ObjectType and ArgumentCount.
constexpr unsigned MethodFlagsBytes = 1;
constexpr unsigned FieldFlagsBytes = 1;
constexpr unsigned MutexFlagsBytes = 1;
constexpr unsigned RegionSpaceBytes = 1;
constexpr unsigned MaxNamespaceDepth = 24;
constexpr unsigned MaxRegionOperandDepth = 8;

class AmlReader {
public:
    AmlReader(const uint8_t* bytes,uint32_t length) : cursor_(bytes),left_(length) {}
    uint32_t Remaining() const { return left_; }
    const uint8_t* Cursor() const { return cursor_; }
    uint8_t Peek() const { return left_?*cursor_:0; }
    bool Byte(uint8_t& value)
    {
        if (!left_) return false;
        value=*cursor_++;
        --left_;
        return true;
    }
    bool Skip(uint32_t count)
    {
        if (count>left_) return false;
        cursor_+=count;
        left_-=count;
        return true;
    }
    bool PackageLength(uint32_t& length)
    {
        uint8_t lead=0;
        if (!Byte(lead)) return false;
        const unsigned more=lead>>6;
        if (more && (lead&0x30)) return false;
        length=lead&(more?0x0f:0x3f);
        for (unsigned i=0;i<more;++i) {
            uint8_t part=0;
            if (!Byte(part)) return false;
            length|=uint32_t(part)<<(4+8*i);
        }
        return true;
    }
    bool Package(AmlReader& contents)
    {
        const auto before=left_;
        uint32_t length=0;
        if (!PackageLength(length)) return false;
        const auto prefix=before-left_;
        if (length<prefix || length>before) return false;
        const uint32_t payload=length-prefix;
        contents=AmlReader(cursor_,payload);
        return Skip(payload);
    }
    bool Integer(uint64_t& value)
    {
        uint8_t opcode=0;
        if (!Byte(opcode)) return false;
        if (opcode == ZeroOp || opcode == OneOp || opcode == OnesOp) {
            value=opcode==OnesOp?~uint64_t{0}:opcode;
            return true;
        }
        unsigned width=0;
        switch (opcode) {
        case BytePrefix: width=1; break;
        case WordPrefix: width=2; break;
        case DWordPrefix: width=4; break;
        case QWordPrefix: width=8; break;
        default: return false;
        }
        value=0;
        for (unsigned i=0;i<width;++i) {
            uint8_t part=0;
            if (!Byte(part)) return false;
            value|=uint64_t(part)<<(8*i);
        }
        return true;
    }
private:
    const uint8_t* cursor_;
    uint32_t left_;
};

struct AmlPath {
    uint32_t minDepth=0,maxDepth=0;
    bool rootS5=false;
    uint32_t lastSegment=0;
};

inline bool Segment(AmlReader& aml,bool& s5,uint32_t* packed=nullptr)
{
    constexpr uint8_t expected[]={'_','S','5','_'};
    s5=true;
    uint32_t value=0;
    for (unsigned i=0;i<4;++i) {
        uint8_t part=0;
        if (!aml.Byte(part) ||
            !(part=='_' || (part>='A' && part<='Z') || (i && part>='0' && part<='9'))) return false;
        s5&=part==expected[i];
        value=(value<<8)|part;
    }
    if (packed) *packed=value;
    return true;
}

inline bool NamePath(AmlReader& aml,AmlPath scope,AmlPath& path,bool scopeLookup=false)
{
    bool anchored=false;
    if (aml.Peek()==RootChar) {
        if (!aml.Skip(1)) return false;
        scope={};
        anchored=true;
    } else {
        while (aml.Peek()==ParentPrefixChar) {
            if (!scope.minDepth || !aml.Skip(1)) return false;
            --scope.minDepth;
            --scope.maxDepth;
            scope.rootS5=false;
            anchored=true;
        }
    }
    uint8_t segments=1;
    switch (aml.Peek()) {
    case NullName:
        if (!scopeLookup || !anchored || !aml.Skip(1)) return false;
        path=scope;
        return true;
    case DualNamePrefix:
        if (!aml.Skip(1)) return false;
        segments=2;
        break;
    case MultiNamePrefix:
        if (!aml.Skip(1) || !aml.Byte(segments) || !segments) return false;
        break;
    default: break;
    }
    bool s5=false;
    uint32_t lastSegment=0;
    for (unsigned i=0;i<segments;++i)
        if (!Segment(aml,s5,&lastSegment)) return false;
    // Unanchored Scope may resolve in an ancestor. Conservatively retain
    // that range, so parent prefixes cannot hide another root definition.
    const auto least=scopeLookup && !anchored?0:scope.minDepth;
    path={least+segments,scope.maxDepth+segments,!least && segments==1 && s5,lastSegment};
    return true;
}

inline bool DataObject(AmlReader& aml)
{
    const auto opcode=aml.Peek();
    if (opcode==StringPrefix) {
        if (!aml.Skip(1)) return false;
        uint8_t ch=0;
        while (aml.Byte(ch)) if (!ch) return true;
        return false;
    }
    if (opcode==BufferOp || opcode==PackageOp || opcode==VarPackageOp) {
        AmlReader body(nullptr,0);
        if (!aml.Skip(1) || !aml.Package(body)) return false;
        // Skip payload at its structural boundary. Require a static buffer
        // size or element count so this loader never follows an invocation.
        uint64_t size=0;
        uint8_t count=0;
        return opcode==PackageOp?body.Byte(count):body.Integer(size);
    }
    uint64_t unused=0;
    return aml.Integer(unused);
}

inline bool S5Package(AmlReader& aml,uint8_t& typeA,uint8_t& typeB)
{
    uint8_t op=0,count=0;
    AmlReader body(nullptr,0);
    uint64_t a=0,b=0;
    if (!aml.Byte(op) || op!=PackageOp || !aml.Package(body) || !body.Byte(count) || count<2 ||
        !body.Integer(a) || !body.Integer(b) || a>7 || b>7) return false;

    // Historical firmware emits reserved trailing integer slots. Trailing
    // uninitialized elements are permitted by AML; surplus bytes are not.
    for (unsigned i=2;body.Remaining();++i) {
        uint64_t unused=0;
        if (i>=count || !body.Integer(unused)) return false;
    }
    typeA=static_cast<uint8_t>(a);
    typeB=static_cast<uint8_t>(b);
    return true;
}

// A NameSeg in a TermArg could instead invoke a method and consume further
// operands. Rewalk the entire table after collecting region references. Each
// name must occur as a field and must not be declared as a method, an external
// or an alias target anywhere in the table. The caller refuses this extension
// with additional definition tables, which could change the namespace.
struct RegionReferences {
    static constexpr unsigned Capacity=16;
    uint32_t names[Capacity]{};
    unsigned count=0;
    uint32_t fields=0;
    bool checking=false;

    bool Mention(uint32_t name)
    {
        for (unsigned i=0;i<count;++i)
            if (names[i]==name) return true;
        if (checking || count==Capacity) return false;
        names[count++]=name;
        return true;
    }

    bool MayInvoke(uint32_t name) const
    {
        if (!checking) return false;
        for (unsigned i=0;i<count;++i)
            if (names[i]==name) return true;
        return false;
    }

    void Field(uint32_t name)
    {
        if (!checking) return;
        for (unsigned i=0;i<count;++i)
            if (names[i]==name) fields|=1u<<i;
    }

    bool AllFields() const {return fields==((1u<<count)-1);}
};

inline bool RegionOperand(AmlReader& aml,RegionReferences* refs,unsigned depth=0)
{
    if (depth>MaxRegionOperandDepth) return false;
    AmlReader literal=aml;
    uint64_t value=0;
    if (literal.Integer(value)) {aml=literal;return true;}
    if (!refs) return false;
    if (aml.Peek()==AddOp) { // Add with a discarded result, no assignment.
        return aml.Skip(1) && RegionOperand(aml,refs,depth+1) &&
               RegionOperand(aml,refs,depth+1) && aml.Peek()==NullName && aml.Skip(1);
    }
    bool isS5=false;
    uint32_t segment=0;
    return aml.Peek()>='A' && aml.Peek()<='Z' && Segment(aml,isS5,&segment) &&
           refs->Mention(segment);
}

inline bool FieldList(AmlReader& field,AmlPath scope,RegionReferences* refs)
{
    while (field.Remaining()) {
        uint32_t width=0;
        switch (field.Peek()) {
        case ReservedField:
            if (!field.Skip(1) || !field.PackageLength(width)) return false;
            break;
        case AccessField:
            if (!field.Skip(AccessFieldBytes)) return false;
            break;
        case ConnectField: {
            if (!field.Skip(1)) return false;
            AmlPath resource{};
            if (!(field.Peek()==BufferOp?DataObject(field):NamePath(field,scope,resource))) return false;
            break;
        }
        case ExtendedAccessField:
            if (!field.Skip(ExtendedAccessFieldBytes)) return false;
            break;
        default: {
            bool s5=false;
            uint32_t segment=0;
            if (!Segment(field,s5,&segment) || (!scope.minDepth && s5) || !field.PackageLength(width)) return false;
            if (refs) refs->Field(segment);
            break;
        }
        }
    }
    return true;
}

struct S5State {
    const uint8_t* term=nullptr;
    bool found=false;
    uint8_t typeA=0,typeB=0;
};

inline bool NamespaceNameTerm(AmlReader& aml,AmlPath scope,S5State& s5)
{
    AmlPath name{};
    if (!NamePath(aml,scope,name)) return false;
    if (!name.rootS5) return DataObject(aml);
    if (name.minDepth!=name.maxDepth || s5.found || !S5Package(aml,s5.typeA,s5.typeB))
        return false;
    s5.found=true;
    return true;
}

inline bool NamespaceDeclaration(AmlReader& aml,AmlPath scope,uint8_t op,RegionReferences* refs)
{
    AmlPath name{};
    switch (op) {
    case AliasOp: {
        AmlPath source{};
        if (!NamePath(aml,scope,source) || !NamePath(aml,scope,name) || name.rootS5)
            return false;
        break;
    }
    case MethodOp: {
        // A method body is executable bytecode and is skipped as a package.
        AmlReader body(nullptr,0);
        if (!aml.Package(body) || !NamePath(body,scope,name) || name.rootS5 || !body.Skip(MethodFlagsBytes))
            return false;
        break;
    }
    case ExternalOp:
        if (!NamePath(aml,scope,name) || !aml.Skip(ExternalTypeBytes)) return false;
        break;
    default: return false;
    }
    return !refs || !refs->MayInvoke(name.lastSegment);
}

inline bool ReadNamespaceContainer(AmlReader& aml,AmlPath scope,uint8_t op,
                                   AmlReader& body,AmlPath& name)
{
    if (!aml.Package(body) || !NamePath(body,scope,name,op==ScopeOp) || name.rootS5) return false;
    const unsigned fixedBytes=op==ProcessorOp?ProcessorFixedBytes:
                              op==PowerResourceOp?PowerResourceFixedBytes:0;
    return !fixedBytes || body.Skip(fixedBytes);
}

inline bool NamespaceFieldTerm(AmlReader& aml,AmlPath scope,uint8_t op,RegionReferences* refs)
{
    AmlReader body(nullptr,0);
    AmlPath source{};
    uint64_t bank=0;
    return aml.Package(body) && NamePath(body,scope,source) &&
           (op==FieldOp || NamePath(body,scope,source)) &&
           (op!=BankFieldOp || body.Integer(bank)) &&
           body.Skip(FieldFlagsBytes) && FieldList(body,scope,refs);
}

inline bool NamespaceExtendedTerm(AmlReader& aml,AmlPath scope,uint8_t op,RegionReferences* refs)
{
    AmlPath name{};
    switch (op) {
    case MutexOp:
    case EventOp:
        return NamePath(aml,scope,name) && !name.rootS5 && (op!=MutexOp || aml.Skip(MutexFlagsBytes));
    case OperationRegionOp:
        return NamePath(aml,scope,name) && !name.rootS5 && aml.Skip(RegionSpaceBytes) &&
               RegionOperand(aml,refs) && RegionOperand(aml,refs);
    case FieldOp:
    case IndexFieldOp:
    case BankFieldOp:
        return NamespaceFieldTerm(aml,scope,op,refs);
    default: return false;
    }
}

inline bool NamespaceTerms(AmlReader aml,AmlPath scope,unsigned level,S5State& s5,RegionReferences* refs)
{
    if (level>MaxNamespaceDepth) return false;
    while (aml.Remaining()) {
        s5.term=aml.Cursor();
        uint8_t op=0;
        aml.Byte(op);
        switch (op) {
        case AliasOp:
        case MethodOp:
        case ExternalOp:
            if (!NamespaceDeclaration(aml,scope,op,refs)) return false;
            break;
        case NameOp:
            if (!NamespaceNameTerm(aml,scope,s5)) return false;
            break;
        case ScopeOp:
        case ExtOpPrefix: {
            if (op==ExtOpPrefix) {
                if (!aml.Byte(op)) return false;
                if (op!=DeviceOp && op!=ProcessorOp && op!=PowerResourceOp && op!=ThermalZoneOp) {
                    if (!NamespaceExtendedTerm(aml,scope,op,refs)) return false;
                    break;
                }
            }
            AmlReader body(nullptr,0);
            AmlPath name{};
            // Finish parsing the container before recursing so a helper
            // frame does not accumulate at each namespace level.
            if (!ReadNamespaceContainer(aml,scope,op,body,name) ||
                !NamespaceTerms(body,name,level+1,s5,refs)) return false;
            break;
        }
        case NoopOp:
            break;
        default:
            // Unknown load-time terms can create or change namespace objects.
            return false;
        }
    }
    return true;
}

} // namespace acpi_s5

// Resolve only a literal root _S5 package. The caller first validates the SDT
// checksum and supplies only its AML body. Executable definitions, unsupported
// load-time syntax, malformed namespace terms and duplicate definitions fail closed.
inline AcpiS5Result AcpiReadStaticS5(const uint8_t* aml,uint32_t size,uint8_t& typeA,uint8_t& typeB,
                                         uint32_t* failureOffset=nullptr,
                                         bool* usedRegionReferences=nullptr)
{
    if (failureOffset) *failureOffset=0;
    if (usedRegionReferences) *usedRegionReferences=false;
    if (!aml || size>1024*1024) return AcpiS5Result::Unsupported;
    acpi_s5::S5State s5{};
    acpi_s5::RegionReferences refs{};
    const auto read=[&]() {
        s5={};
        return acpi_s5::NamespaceTerms({aml,size},{},0,s5,usedRegionReferences?&refs:nullptr);
    };
    const auto refuse=[&]() {
        if (failureOffset && s5.term) *failureOffset=uint32_t(s5.term-aml);
        return AcpiS5Result::Unsupported;
    };
    if (!read()) return refuse();
    if (refs.count) {
        refs.checking=true;
        if (!read() || !refs.AllFields()) return refuse();
        *usedRegionReferences=true;
    }
    if (!s5.found) return AcpiS5Result::Absent;
    typeA=s5.typeA;
    typeB=s5.typeB;
    return AcpiS5Result::Found;
}

} // namespace brook
