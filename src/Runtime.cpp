#include "Runtime.h"
#include "Version.h"
#include "../third_party/json/json.hpp"
#include "../third_party/minhook/include/MinHook.h"
#include "../third_party/minhook/src/hde/hde64.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bcrypt.h>
#include <dbghelp.h>
#include <chrono>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sddl.h>
#include <set>
#include <sstream>
#include <condition_variable>
#include <stdexcept>
#include <thread>
#include <cmath>
#include <optional>
#include <psapi.h>
#include <random>
#include <tlhelp32.h>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace {
using Json = nlohmann::json;
EngineAnchors engine;
std::filesystem::path logDirectory;
std::atomic<bool> enabled{false};
uintptr_t gameThreadIdAddress{};
DWORD gameThreadId{};
uint32_t receiveTickName{};
std::string session;
using ProcessEvent = void (*)(void *, void *, void *);
ProcessEvent originalEvent{};

void LogRuntime(const std::string &text) {
    Log(logDirectory, "ConanPublicServerImprovements.log", text);
}
[[noreturn]] void Fail(const std::string &message) {
    throw std::runtime_error(message);
}

struct Handle {
    int index{};
    int serial{};
};
Objects CurrentObjects() {
    auto objects = engine.objects;
    objects.chunks = Get<uintptr_t>(objects.address);
    objects.count = Get<int>(objects.address + objects.countOffset);
    if (!objects.chunks || objects.count < 1000 || objects.count > 4000000)
        Fail("registry_unavailable");
    return objects;
}
uintptr_t ItemAddress(const Objects &objects, int index) {
    if (index < 0 || index >= objects.count)
        return 0;
    auto chunk = objects.chunked ? Get<uintptr_t>(objects.chunks + (index / 65536) * 8) : objects.chunks;
    return chunk + (objects.chunked ? index % 65536 : index) * objects.stride;
}
uintptr_t Resolve(Handle handle, bool allowUnassigned = false) {
    if (handle.serial <= 0 && !allowUnassigned)
        Fail("unassigned_object_serial");
    auto objects = CurrentObjects();
    auto item = ItemAddress(objects, handle.index);
    if (!item || Get<int>(item + 16) != handle.serial)
        Fail("stale_object_handle");
    // This exact build's FUObjectItem has internal flags in the high dword at +0.
    if (Get<uint32_t>(item + 4) & 0x10200000)
        Fail("object_pending_gc");
    auto object = Get<uintptr_t>(item + objects.objectOffset);
    if (!object || Get<int>(object + 0xc) != handle.index)
        Fail("stale_object_handle");
    return object;
}
Handle Ref(uintptr_t object, bool allowUnassigned = false) {
    if (!object)
        Fail("null_object");
    Handle handle{Get<int>(object + 0xc), 0};
    auto objects = CurrentObjects();
    auto item = ItemAddress(objects, handle.index);
    if (!item || Get<uintptr_t>(item + objects.objectOffset) != object)
        Fail("unregistered_object");
    handle.serial = Get<int>(item + 16);
    if (Resolve(handle, allowUnassigned) != object)
        Fail("object_changed_during_lookup");
    return handle;
}
std::string ObjectName(uintptr_t object) {
    auto name = Name(engine.names, Get<uint32_t>(object + 0x18));
    auto number = Get<uint32_t>(object + 0x1c);
    if (number)
        name += "_" + std::to_string(number - 1);
    return name;
}
bool ClassIs(uintptr_t klass, uintptr_t target) {
    std::set<uintptr_t> seen;
    while (klass && seen.size() < 128 && seen.insert(klass).second) {
        if (klass == target)
            return true;
        klass = Get<uintptr_t>(klass + 0x40);
    }
    return false;
}
struct ClassEntry {
    uintptr_t klass{};
    uintptr_t cdo{};
};
std::map<std::string, ClassEntry> classes;
std::map<std::string, uintptr_t> structs;
uintptr_t Class(const std::string &name) {
    auto found = classes.find(name);
    if (found == classes.end() || !found->second.klass)
        Fail("class_not_found:" + name);
    Ref(found->second.klass, true);
    return found->second.klass;
}
void RequireClass(uintptr_t object, const std::string &name) {
    if (!ClassIs(Get<uintptr_t>(object + 0x10), Class(name)))
        Fail("wrong_object_class:" + name);
}

// Worker snapshots contain only handles. Game-thread execution revalidates every handle.
// SnapshotRange visits the object slots [begin, end) (end clipped to the table) and returns the table's size, so a
// long walk can be split across ticks.
template <class Visitor> int SnapshotRange(int begin, int end, Visitor visit) {
    auto objects = CurrentObjects();
    end = std::min(end, objects.count);
    for (int first = (std::max(begin, 0) / 65536) * 65536; first < end; first += 65536) {
        auto count = std::min(65536, objects.count - first);
        auto chunk = objects.chunked ? Get<uintptr_t>(objects.chunks + (first / 65536) * 8)
                                     : objects.chunks + first * objects.stride;
        auto from = std::max(begin - first, 0), to = std::min(end - first, count);
        if (from >= to)
            continue;
        std::vector<unsigned char> items(static_cast<size_t>(to - from) * objects.stride);
        if (!Read(chunk + static_cast<uintptr_t>(from) * objects.stride, items.data(), items.size()))
            continue;
        for (int local = from; local < to; ++local) {
            auto item = items.data() + (local - from) * objects.stride;
            uintptr_t object{};
            uint32_t flags{};
            int serial{};
            memcpy(&object, item + objects.objectOffset, 8);
            memcpy(&flags, item + 4, 4);
            memcpy(&serial, item + 16, 4);
            if (!object || (flags & 0x10200000))
                continue;
            std::array<unsigned char, 48> header{};
            if (!Read(object, header.data(), header.size()))
                continue;
            int index{};
            uintptr_t klass{};
            uint32_t objectFlags{};
            memcpy(&index, header.data() + 0xc, 4);
            memcpy(&klass, header.data() + 0x10, 8);
            memcpy(&objectFlags, header.data() + 8, 4);
            if (index != first + local || !klass)
                continue;
            visit(object, klass, objectFlags, Handle{index, serial});
        }
    }
    return objects.count;
}
template <class Visitor> void Snapshot(Visitor visit) {
    SnapshotRange(0, INT_MAX, visit);
}
void IndexClasses() {
    // Native Class objects are rooted and metadata remains stable after initialization.
    auto objects = CurrentObjects();
    uintptr_t metaClass{};
    for (int i = 0; i < std::min(objects.count, 4096); ++i) {
        auto object = ObjectAt(objects, i);
        auto klass = Get<uintptr_t>(object + 0x10);
        if (Name(engine.names, Get<uint32_t>(klass + 0x18)) == "Class") {
            metaClass = klass;
            break;
        }
    }
    if (!metaClass)
        Fail("native_metaclass_not_found");
    std::map<uintptr_t, bool> isClass;
    Snapshot([&](uintptr_t object, uintptr_t klass, uint32_t, Handle) {
        auto found = isClass.find(klass);
        bool match = found != isClass.end() ? found->second : (isClass[klass] = ClassIs(klass, metaClass));
        if (!match)
            return;
        auto outer = Get<uintptr_t>(object + 0x20);
        auto package = ObjectName(outer);
        if (package != "/Script/ConanSandbox" && package != "/Script/Engine" && package != "/Script/CoreUObject")
            return;
        auto name = ObjectName(object);
        if (classes.count(name))
            Fail("ambiguous_native_class:" + name);
        classes[name].klass = object;
    });
    std::map<uintptr_t, std::string> classNames;
    for (auto &pair : classes)
        classNames[pair.second.klass] = pair.first;
    auto scriptStruct = classes.count("ScriptStruct") ? classes.at("ScriptStruct").klass : 0;
    if (!scriptStruct)
        Fail("native_script_struct_class_not_found");
    Snapshot([&](uintptr_t object, uintptr_t klass, uint32_t flags, Handle) {
        if ((flags & 0x10) && classNames.count(klass))
            classes[classNames.at(klass)].cdo = object;
        if (klass != scriptStruct)
            return;
        auto package = ObjectName(Get<uintptr_t>(object + 0x20));
        if (package.rfind("/Script/", 0) != 0)
            return;
        // Duplicate short names stay unresolvable; the package-qualified name always resolves.
        auto name = ObjectName(object);
        structs[name] = structs.count(name) ? 0 : object;
        structs[package.substr(8) + "." + name] = object;
    });
    LogRuntime("Indexed native classes=" + std::to_string(classes.size()) +
               " structs=" + std::to_string(structs.size()));
}

struct Property {
    std::string name, type;
    uintptr_t address{};
    int offset{}, size{}, arrayDim{};
    uint64_t flags{};
    uint8_t boolOffset{}, boolMask{};
};
// Every memory read here is a ReadProcessMemory system call, so reflection data that cannot change
// while its owner stays loaded is decoded once and afterwards only revalidated with a few reads.
// Telemetry decodes the same enums and structs for every player several times a second.
struct CachedEnum {
    uint64_t name{};
    uintptr_t names{};
    int count{};
    std::map<std::string, int> values;
};
std::mutex enumCacheMutex; // held only for map access
std::unordered_map<uintptr_t, CachedEnum> enumCache;
constexpr size_t reflectionCacheLimit = 8192;
std::map<std::string, int> Enumerators(const Property &property) {
    uintptr_t enumeration{};
    if (property.type == "ByteProperty")
        enumeration = Get<uintptr_t>(property.address + 0x70);
    else if (property.type == "EnumProperty")
        enumeration = Get<uintptr_t>(property.address + 0x78);
    else
        return {};
    if (!enumeration)
        return {};
    std::optional<CachedEnum> cached;
    {
        std::lock_guard<std::mutex> lock(enumCacheMutex);
        if (auto found = enumCache.find(enumeration); found != enumCache.end())
            cached = found->second;
    }
    if (cached && Get<uint64_t>(enumeration + 0x18) == cached->name && Get<uintptr_t>(enumeration + 0x40) == cached->names &&
        Get<int>(enumeration + 0x50) == cached->count)
        return cached->values;
    Ref(enumeration, true);
    RequireClass(enumeration, "Enum");
    // This build stores parallel tagged name/value arrays, not the older pair TArray.
    auto names = Get<uintptr_t>(enumeration + 0x40), values = Get<uintptr_t>(enumeration + 0x48);
    auto count = Get<int>(enumeration + 0x50);
    if (!(names & 1) || !(values & 1) || count < 1 || count > 256)
        Fail("enum_layout_not_validated");
    CachedEnum entry{Get<uint64_t>(enumeration + 0x18), names, count, {}};
    names &= ~uintptr_t(1);
    values &= ~uintptr_t(1);
    auto prefix = ObjectName(enumeration) + "::";
    for (int i = 0; i < count; ++i) {
        auto name = Name(engine.names, Get<uint32_t>(names + i * 8));
        auto value = Get<int64_t>(values + i * 8);
        if (name.rfind(prefix, 0) != 0 || value < -1 || value > INT32_MAX)
            Fail("enum_entry_not_validated:" + name);
        entry.values[name.substr(prefix.size())] = static_cast<int>(value);
    }
    {
        std::lock_guard<std::mutex> lock(enumCacheMutex);
        if (enumCache.size() >= reflectionCacheLimit)
            enumCache.clear();
        enumCache[enumeration] = entry;
    }
    return entry.values;
}
Property FieldAt(uintptr_t field) {
    auto type = Get<uintptr_t>(field + 8);
    Property p{Name(engine.names, Get<uint32_t>(field + 0x20)),
               Name(engine.names, Get<uint32_t>(type + 8)),
               field,
               Get<int>(field + 0x44),
               Get<int>(field + 0x34),
               Get<int>(field + 0x30),
               Get<uint64_t>(field + 0x38),
               Get<uint8_t>(field + 0x71),
               Get<uint8_t>(field + 0x73)};
    if (p.name.empty() || p.type.empty() || p.offset < 0 || p.offset > 0x100000 || p.size <= 0 ||
        p.size > 0x100000 || p.arrayDim <= 0)
        Fail("invalid_reflection_field");
    return p;
}
// A struct's field chain is fixed once it is linked; a cached walk is used while the struct keeps its
// name and its first field. A walk costs about 18 reads per field.
struct CachedFields {
    uint64_t name{};
    uintptr_t first{};
    std::vector<Property> fields;
};
std::mutex fieldsCacheMutex; // held only for map access
std::unordered_map<uintptr_t, CachedFields> fieldsCache;
std::vector<Property> Fields(uintptr_t structure) {
    auto name = Get<uint64_t>(structure + 0x18);
    auto first = Get<uintptr_t>(structure + 0x50);
    {
        std::lock_guard<std::mutex> lock(fieldsCacheMutex);
        if (auto found = fieldsCache.find(structure);
            found != fieldsCache.end() && found->second.name == name && found->second.first == first)
            return found->second.fields;
    }
    std::vector<Property> fields;
    std::set<uintptr_t> seen;
    auto field = first;
    while (field && seen.size() < 512 && seen.insert(field).second) {
        fields.push_back(FieldAt(field));
        field = Get<uintptr_t>(field + 0x18);
    }
    if (field)
        Fail("invalid_reflection_chain");
    if (structure && first && name) {
        std::lock_guard<std::mutex> lock(fieldsCacheMutex);
        if (fieldsCache.size() >= reflectionCacheLimit)
            fieldsCache.clear();
        fieldsCache[structure] = {name, first, fields};
    }
    return fields;
}
// FStructProperty::Struct and FObjectProperty::PropertyClass follow the 0x70-byte FProperty base.
std::string StructType(const Property &p) {
    if (p.type != "StructProperty")
        return {};
    auto structure = Get<uintptr_t>(p.address + 0x70);
    return structure ? ObjectName(structure) : std::string{};
}
// An array's inner property is owned by the array: accept a candidate only if
// it decodes as a property whose owner field points back at this array.
std::optional<Property> ArrayInner(const Property &p) {
    if (p.type != "ArrayProperty")
        return std::nullopt;
    for (int offset : {0x70, 0x78}) {
        auto candidate = Get<uintptr_t>(p.address + offset);
        if (!candidate || Get<uintptr_t>(candidate + 0x10) != p.address)
            continue;
        try {
            auto inner = FieldAt(candidate);
            if (inner.type.size() > 8 && inner.type.compare(inner.type.size() - 8, 8, "Property") == 0)
                return inner;
        } catch (...) {
        }
    }
    return std::nullopt;
}
// Reads a bounded engine FString (TArray<TCHAR>) without taking ownership.
std::string ReadFString(uintptr_t address) {
    auto data = Get<uintptr_t>(address);
    auto count = Get<int>(address + 8), capacity = Get<int>(address + 12);
    if (count < 0 || count > 1024 || capacity < count || capacity > 4096)
        Fail("invalid_engine_string");
    if (!count)
        return {};
    std::vector<wchar_t> text(static_cast<size_t>(count));
    if (!Read(data, text.data(), text.size() * 2) || text.back() != L'\0')
        Fail("invalid_engine_string");
    auto size =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), count - 1, nullptr, 0, nullptr, nullptr);
    if (count > 1 && size <= 0)
        Fail("invalid_engine_string_encoding");
    std::string result(size, '\0');
    if (size)
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), count - 1, result.data(), size, nullptr,
                            nullptr);
    return result;
}
// Reflection metadata is stable while its class is loaded, so a lookup is decoded once per
// (class, name) and afterwards only revalidated. Decoding walks every field of every ancestor
// with thousands of reads; on the game thread that cost ~10 ms per online player per "players".
// A cached entry is used only while the class keeps its name and the field still has its name
// and still has the same owner; anything else falls back to the full walk.
struct CachedMember {
    Property property;
    uintptr_t owner{};
    uint32_t fieldName{};
    uint32_t className{};
};
std::mutex memberCacheMutex; // held only for map access, never while reading engine memory
std::map<std::pair<uintptr_t, std::string>, CachedMember> memberCache;
Property Member(uintptr_t object, const std::string &name) {
    auto start = Get<uintptr_t>(object + 0x10);
    auto key = std::make_pair(start, name);
    std::optional<CachedMember> cached;
    {
        std::lock_guard<std::mutex> lock(memberCacheMutex);
        if (auto found = memberCache.find(key); found != memberCache.end())
            cached = found->second;
    }
    if (cached && Get<uint32_t>(start + 0x18) == cached->className &&
        Get<uintptr_t>(cached->property.address + 0x10) == cached->owner &&
        Get<uint32_t>(cached->property.address + 0x20) == cached->fieldName) {
        return cached->property;
    }
    std::set<uintptr_t> seen;
    for (auto klass = start; klass && seen.size() < 128 && seen.insert(klass).second;
         klass = Get<uintptr_t>(klass + 0x40))
        for (auto &p : Fields(klass))
            if (p.name == name) {
                // The owner field may carry tag bits, so it is compared as read rather than to klass.
                CachedMember entry{p, Get<uintptr_t>(p.address + 0x10), Get<uint32_t>(p.address + 0x20),
                                   Get<uint32_t>(start + 0x18)};
                {
                    std::lock_guard<std::mutex> lock(memberCacheMutex);
                    memberCache[key] = entry;
                }
                return p;
            }
    Fail("member_not_found:" + name);
}
uintptr_t PointerMember(uintptr_t object, const std::string &name) {
    auto field = Member(object, name);
    if (field.type != "ObjectProperty" || field.size != 8 || field.arrayDim != 1)
        Fail("member_is_not_object_pointer:" + name);
    auto value = Get<uintptr_t>(object + field.offset);
    if (value)
        Ref(value, true);
    return value;
}
template <class T> T ScalarMember(uintptr_t object, const std::string &name, const std::string &type) {
    auto field = Member(object, name);
    if (field.type != type || field.size != sizeof(T) || field.arrayDim != 1)
        Fail("member_schema_mismatch:" + name);
    return Get<T>(object + field.offset);
}
std::string StringMember(uintptr_t object, const std::string &name) {
    auto field = Member(object, name);
    if (field.type != "StrProperty" || field.size != 16 || field.arrayDim != 1)
        Fail("member_is_not_string:" + name);
    return ReadFString(object + field.offset);
}
// Persistent Conan IDs are 8-byte wrapper structs. Accept only a wrapper whose
// sole reflected member is a 64-bit integer at offset zero.
int64_t StableIdMember(uintptr_t object, const std::string &name) {
    auto field = Member(object, name);
    if (field.type != "StructProperty" || field.size != 8 || field.arrayDim != 1)
        Fail("stable_id_schema_mismatch:" + name);
    auto members = Fields(Get<uintptr_t>(field.address + 0x70));
    if (members.size() != 1 || members[0].offset != 0 || members[0].size != 8 ||
        (members[0].type != "Int64Property" && members[0].type != "UInt64Property"))
        Fail("stable_id_schema_mismatch:" + name);
    return Get<int64_t>(object + field.offset);
}
// Elements of a reflected TArray<UObject*>; every element is checked against the registry.
std::vector<uintptr_t> ObjectArrayMember(uintptr_t object, const std::string &name, int limit) {
    auto field = Member(object, name);
    auto inner = ArrayInner(field);
    if (field.type != "ArrayProperty" || field.size != 16 || !inner || inner->type != "ObjectProperty" ||
        inner->size != 8)
        Fail("member_is_not_object_array:" + name);
    auto data = Get<uintptr_t>(object + field.offset);
    auto count = Get<int>(object + field.offset + 8), capacity = Get<int>(object + field.offset + 12);
    if (count < 0 || count > limit || capacity < count)
        Fail("object_array_size_not_supported:" + name);
    std::vector<uintptr_t> values(static_cast<size_t>(count));
    if (count && !Read(data, values.data(), values.size() * 8))
        Fail("object_array_unreadable:" + name);
    for (auto value : values)
        if (value)
            Ref(value, true);
    return values;
}
struct Function {
    uintptr_t address{};
    uint32_t flags{};
    int size{};
    std::vector<Property> parameters;
};
// Resolved functions are kept like members: revalidated by name, outer and class name on use.
struct CachedFunction {
    Function function;
    uintptr_t outer{};
    uint32_t functionName{};
    uint32_t className{};
};
std::mutex functionCacheMutex; // held only for map access
std::map<std::pair<uintptr_t, std::string>, CachedFunction> functionCache;
Function ResolveFunction(uintptr_t klass, const std::string &name) {
    std::set<uintptr_t> classesSeen;
    for (; klass && classesSeen.size() < 128 && classesSeen.insert(klass).second;
         klass = Get<uintptr_t>(klass + 0x40)) {
        auto field = Get<uintptr_t>(klass + 0x48);
        std::set<uintptr_t> seen;
        while (field && seen.size() < 8192 && seen.insert(field).second) {
            if (ObjectName(field) == name && Get<uintptr_t>(field + 0x20) == klass &&
                ClassIs(Get<uintptr_t>(field + 0x10), Class("Function"))) {
                Function fn{field, Get<uint32_t>(field + 0xb0), Get<uint16_t>(field + 0xb6), {}};
                if (fn.size > 512)
                    Fail("parameter_frame_too_large");
                for (auto &p : Fields(field))
                    if (p.flags & 0x80) {
                        if (p.arrayDim != 1 || p.offset + p.size > fn.size)
                            Fail("invalid_parameter_bounds");
                        fn.parameters.push_back(p);
                    }
                if (fn.parameters.size() != Get<uint8_t>(field + 0xb4))
                    Fail("parameter_count_mismatch");
                return fn;
            }
            field = Get<uintptr_t>(field + 0x28);
        }
    }
    Fail("function_not_found:" + name);
}
Function FindFunction(uintptr_t klass, const std::string &name) {
    auto key = std::make_pair(klass, name);
    std::optional<CachedFunction> cached;
    {
        std::lock_guard<std::mutex> lock(functionCacheMutex);
        if (auto found = functionCache.find(key); found != functionCache.end())
            cached = found->second;
    }
    if (cached && Get<uint32_t>(klass + 0x18) == cached->className &&
        Get<uintptr_t>(cached->function.address + 0x20) == cached->outer &&
        Get<uint32_t>(cached->function.address + 0x18) == cached->functionName)
        return cached->function;
    auto fn = ResolveFunction(klass, name);
    CachedFunction entry{fn, Get<uintptr_t>(fn.address + 0x20), Get<uint32_t>(fn.address + 0x18),
                         Get<uint32_t>(klass + 0x18)};
    {
        std::lock_guard<std::mutex> lock(functionCacheMutex);
        functionCache[key] = entry;
    }
    return fn;
}

struct Value {
    Value(std::string type, uint64_t bits, int size, std::string structName = {},
          std::vector<unsigned char> bytes = {})
        : type(std::move(type)), bits(bits), size(size), structName(std::move(structName)), bytes(std::move(bytes)) {}
    std::string type;
    uint64_t bits{};
    int size{};
    std::string structName;
    std::vector<unsigned char> bytes;
};
// Plain numeric structs (for example StableId) cross the frame when every reflected
// member is a fixed-size number inside the struct and the members cover it without overlap.
bool NumericPodStruct(uintptr_t structure, int size) {
    static const std::set<std::string> numeric = {"Int8Property",  "ByteProperty",  "Int16Property", "UInt16Property",
                                                  "IntProperty",   "UInt32Property", "Int64Property", "UInt64Property",
                                                  "FloatProperty", "DoubleProperty", "NameProperty"};
    // Inherited members (for example StringEnumValue.Name) count toward the layout.
    std::vector<Property> members;
    std::set<uintptr_t> seen;
    for (auto s = structure; s && seen.size() < 8 && seen.insert(s).second; s = Get<uintptr_t>(s + 0x40))
        for (auto &member : Fields(s))
            members.push_back(member);
    if (members.empty())
        return false;
    std::vector<bool> used(static_cast<size_t>(size), false);
    for (auto &member : members) {
        // A whole-byte native bool is plain data too; packed bitfield bools are not accepted.
        auto nativeBool = member.type == "BoolProperty" && member.size == 1 && member.boolMask == 0xff;
        if ((!numeric.count(member.type) && !nativeBool) || member.arrayDim != 1 || member.offset + member.size > size)
            return false;
        for (int i = member.offset; i < member.offset + member.size; ++i) {
            if (used[i])
                return false;
            used[i] = true;
        }
    }
    return true;
}
// Only plain-old-data structs with a validated layout cross the frame.
void RequirePodStruct(uintptr_t structure, int size) {
    auto name = structure ? ObjectName(structure) : std::string{};
    if (name != "Vector" && name != "Rotator") {
        if (!structure || size <= 0 || size > 64 || !NumericPodStruct(structure, size))
            Fail("unsupported_struct:" + name);
        return;
    }
    if (size != 24)
        Fail("unsupported_struct:" + name);
    auto components = Fields(structure);
    if (components.size() != 3)
        Fail("struct_component_schema_mismatch:" + name);
    for (size_t i = 0; i < components.size(); ++i)
        if (components[i].type != "DoubleProperty" || components[i].size != 8 ||
            components[i].offset != static_cast<int>(i) * 8)
            Fail("struct_component_schema_mismatch:" + name);
}
struct Vector3 {
    double x, y, z;
};
Value Triple(const char *name, Vector3 value) {
    if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
        Fail("non_finite_vector");
    Value result("StructProperty", 0, 24, name, std::vector<unsigned char>(24));
    memcpy(result.bytes.data(), &value, 24);
    return result;
}
[[maybe_unused]] Value Int(int value) {
    return {"IntProperty", static_cast<uint32_t>(value), 4};
}
[[maybe_unused]] Value Byte(int value) {
    if (value < 0 || value > 255)
        Fail("enum_value_out_of_range");
    return {"ByteProperty", static_cast<uint64_t>(value), 1};
}
[[maybe_unused]] Value Object(uintptr_t pointer) {
    if (pointer)
        Ref(pointer, true);
    return {"ObjectProperty", pointer, 8};
}
[[maybe_unused]] Value Bool(bool value) {
    return {"BoolProperty", value ? 1u : 0u, 1};
}
[[maybe_unused]] Value Float(float value) {
    uint32_t bits{};
    memcpy(&bits, &value, 4);
    return {"FloatProperty", bits, 4};
}
// A bitwise view of an FText owned by a default object that runtime code never reassigns.
// Only passed to const-reference parameters, so the callee can copy it but never frees ours.
struct Result {
    std::array<unsigned char, 512> bytes{};
    Function function;
};
// Set (game thread only, by OutCall) to let Invoke leave plain numeric output parameters for the function to fill.
bool invokeAllowsNumericOut = false;
// targetResolved: the caller resolved target through the registry earlier in this same game-thread call,
// so it cannot have been collected since; skips the registry check, which costs about 14 reads.
Result Invoke(uintptr_t target, const std::string &name, const std::map<std::string, Value> &arguments,
              const std::string &returnType, int returnSize, bool targetResolved = false) {
    if (GetCurrentThreadId() != gameThreadId || Get<DWORD>(gameThreadIdAddress) != gameThreadId)
        Fail("not_validated_game_thread");
    if (!targetResolved)
        Ref(target, true);
    auto fn = FindFunction(Get<uintptr_t>(target + 0x10), name);
    if (fn.flags & (0x40u | 0x80u | 0x1000u))
        Fail("rpc_invocation_refused");
    if ((Get<uint32_t>(target + 8) & 0x10) && !(fn.flags & 0x2000))
        Fail("nonstatic_call_on_default_object");
    alignas(16) std::array<unsigned char, 512> frame{};
    size_t supplied = 0;
    int returns = 0;
    std::vector<bool> occupied(static_cast<size_t>(fn.size), false);
    for (auto &p : fn.parameters) {
        for (int i = p.offset; i < p.offset + p.size; ++i) {
            if (occupied[i])
                Fail("overlapping_parameters");
            occupied[i] = true;
        }
        if (p.type == "BoolProperty" && (p.boolMask != 0xff || p.boolOffset != 0))
            Fail("packed_bool_not_supported");
        if (p.flags & 0x400) {
            if (p.type != returnType || p.size != returnSize || ++returns != 1)
                Fail("return_schema_mismatch:" + name);
            if (p.type == "StructProperty")
                RequirePodStruct(Get<uintptr_t>(p.address + 0x70), p.size);
            continue;
        }
        // Const reference (ConstParm|OutParm|ReferenceParm) is an input; true outputs are refused.
        if ((p.flags & 0x100) && !(p.flags & 0x2)) {
            static const std::set<std::string> numeric = {"DoubleProperty", "FloatProperty", "IntProperty",
                                                          "ByteProperty", "BoolProperty", "Int64Property"};
            if (invokeAllowsNumericOut && numeric.count(p.type) && p.size <= 8)
                continue;
            Fail("out_parameter_not_supported");
        }
        auto value = std::find_if(arguments.begin(), arguments.end(), [&](const auto &entry) {
            return _stricmp(entry.first.c_str(), p.name.c_str()) == 0;
        });
        if (value == arguments.end())
            Fail("missing_argument:" + name + "." + p.name);
        if (value->second.type != p.type || value->second.size != p.size)
            Fail("argument_schema_mismatch:" + name + "." + p.name);
        if (p.type == "BoolProperty" && (p.boolMask != 0xff || p.boolOffset != 0))
            Fail("packed_bool_not_supported");
        if (p.type == "ObjectProperty" && value->second.bits) {
            auto expectedClass = Get<uintptr_t>(p.address + 0x70);
            Ref(expectedClass, true);
            if (!ClassIs(Get<uintptr_t>(value->second.bits + 0x10), expectedClass))
                Fail("object_argument_class_mismatch:" + p.name);
        }
        if (p.type == "ClassProperty" && value->second.bits) {
            auto metaClass = Get<uintptr_t>(p.address + 0x78);
            Ref(metaClass, true);
            if (!ClassIs(value->second.bits, metaClass))
                Fail("class_argument_constraint_mismatch:" + p.name);
        }
        if (p.type == "TextProperty") {
            if (!(p.flags & 0x2) || p.size != 16 || value->second.bytes.size() != 16)
                Fail("text_argument_must_be_const_reference:" + p.name);
            memcpy(frame.data() + p.offset, value->second.bytes.data(), 16);
            ++supplied;
            continue;
        }
        if (p.type == "StructProperty") {
            auto structure = Get<uintptr_t>(p.address + 0x70);
            RequirePodStruct(structure, p.size);
            if (ObjectName(structure) != value->second.structName ||
                value->second.bytes.size() != static_cast<size_t>(p.size))
                Fail("struct_argument_schema_mismatch:" + p.name);
            memcpy(frame.data() + p.offset, value->second.bytes.data(), p.size);
        } else {
            if (p.size > 8)
                Fail("argument_schema_mismatch:" + name + "." + p.name);
            memcpy(frame.data() + p.offset, &value->second.bits, p.size);
        }
        ++supplied;
    }
    if (supplied != arguments.size() || returns != (returnSize ? 1 : 0))
        Fail("argument_or_return_count_mismatch");
    originalEvent(reinterpret_cast<void *>(target), reinterpret_cast<void *>(fn.address), frame.data());
    return {frame, fn};
}
template <class T> T Return(const Result &result) {
    for (auto &p : result.function.parameters)
        if (p.flags & 0x400) {
            if (p.size != sizeof(T))
                Fail("return_size_mismatch");
            T value{};
            memcpy(&value, result.bytes.data() + p.offset, sizeof(T));
            return value;
        }
    Fail("return_missing");
}

std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return text;
}
// Research search over rooted native metadata. Bounded; reads only reflection data.
uintptr_t Default(const std::string &name) {
    Class(name);
    auto pointer = classes.at(name).cdo;
    if (!pointer)
        Fail("default_object_not_found:" + name);
    Ref(pointer, true);
    return pointer;
}
Value EnumArgument(uintptr_t target, const std::string &function, const std::string &parameter,
                   const std::string &enumerator) {
    auto fn = FindFunction(Get<uintptr_t>(target + 0x10), function);
    for (auto &property : fn.parameters)
        if (_stricmp(property.name.c_str(), parameter.c_str()) == 0) {
            auto values = Enumerators(property);
            if (!values.count(enumerator))
                Fail("enum_value_not_found:" + enumerator);
            auto value = values.at(enumerator);
            if (property.size != 1 || value < 0 || value > 255 ||
                (property.type != "ByteProperty" && property.type != "EnumProperty"))
                Fail("enum_argument_schema_mismatch");
            return {property.type, static_cast<uint64_t>(value), 1};
        }
    Fail("enum_parameter_not_found");
}
Vector3 Location(uintptr_t actor, bool resolved = false) {
    return Return<Vector3>(Invoke(actor, "K2_GetActorLocation", {}, "StructProperty", 24, resolved));
}
Json VectorJson(Vector3 value) {
    return {{"x", value.x}, {"y", value.y}, {"z", value.z}};
}

// Live game mode handles are found by a worker snapshot; the game thread only
// revalidates them. Never block the game thread on this lock.
std::mutex gameModeMutex;
std::vector<Handle> gameModeCandidates;
uintptr_t LiveGameMode() {
    std::unique_lock<std::mutex> lock(gameModeMutex, std::try_to_lock);
    if (!lock.owns_lock())
        Fail("game_mode_lookup_busy");
    for (auto h : gameModeCandidates) {
        try {
            auto mode = Resolve(h);
            RequireClass(mode, "ConanGameMode");
            return mode;
        } catch (...) {
        }
    }
    Fail("live_game_mode_not_found");
}
std::vector<Handle> FindLive(const std::string &className, size_t limit) {
    auto desired = Class(className);
    std::vector<Handle> found;
    std::map<uintptr_t, bool> matches;
    Snapshot([&](uintptr_t, uintptr_t klass, uint32_t flags, Handle h) {
        if (flags & (0x10 | 0x20) || h.serial <= 0)
            return;
        auto known = matches.find(klass);
        bool match = known != matches.end() ? known->second : (matches[klass] = ClassIs(klass, desired));
        if (match && found.size() < limit)
            found.push_back(h);
    });
    return found;
}
void RefreshGameModeCandidates() {
    auto found = FindLive("ConanGameMode", 16);
    std::lock_guard<std::mutex> lock(gameModeMutex);
    gameModeCandidates = std::move(found);
}

// Active players come from GameState.PlayerArray, never from a registry scan.
std::vector<uintptr_t> PlayerStates() {
    auto state = PointerMember(LiveGameMode(), "GameState");
    if (!state)
        Fail("game_state_unavailable");
    RequireClass(state, "GameStateBase");
    std::vector<uintptr_t> result;
    for (auto player : ObjectArrayMember(state, "PlayerArray", 512))
        if (player) {
            RequireClass(player, "PlayerState");
            result.push_back(player);
        }
    return result;
}
// Character state by enumerator name. isAlive is not a death indicator: it stays true after
// KillCharacter (verified with a client); m_CharacterState becomes Dead.
// Stable identity is the platform account plus persisted character/guild IDs.
// Handles are session-scoped targets only.

std::string UtcNow() {
    SYSTEMTIME time{};
    GetSystemTime(&time);
    char text[40]{};
    sprintf_s(text, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", time.wYear, time.wMonth, time.wDay, time.wHour,
              time.wMinute, time.wSecond, time.wMilliseconds);
    return text;
}

// The spawned character behind a session-scoped controller handle. An optional
// expected stable character ID rejects targets that respawned as someone else.
uintptr_t ObjectCall(uintptr_t target, const std::string &function, const std::map<std::string, Value> &arguments,
                     const std::string &className) {
    auto result = Return<uintptr_t>(Invoke(target, function, arguments, "ObjectProperty", 8));
    if (!result)
        Fail("engine_returned_null:" + function);
    Ref(result, true);
    RequireClass(result, className);
    return result;
}
uintptr_t CharacterInventory(uintptr_t character, const std::string &which) {
    if (which == "backpack")
        return ObjectCall(character, "GetBackpackInventory", {}, "ItemInventory");
    if (which == "equipment")
        return ObjectCall(character, "GetEquipmentInventoryNative", {}, "ItemInventory");
    if (which == "hotbar")
        return ObjectCall(character, "GetShortcutBarInventory", {}, "ItemInventory");
    Fail("unsupported_inventory:" + which);
}
// The game's own template factories return null for IDs absent from its tables.
int TemplateCount(uintptr_t inventory, int templateId) {
    return Return<int>(
        Invoke(inventory, "GetNumberOfItemsByTemplate", {{"TemplateId", Int(templateId)}}, "IntProperty", 4));
}
// AddItemTemplate through the engine, verified by the inventory's own template count.
// Chat lines are sent with the game's own ChatRpcData. Its layout is validated once; chat notices are off if it differs.
uintptr_t chatFunction{};
void ValidateChatLayout() {
    auto fn = FindFunction(Class("ConanPlayerController"), "ServerSendChatMessage");
    if (fn.parameters.size() != 1 || fn.parameters[0].type != "StructProperty" || fn.parameters[0].size != 128 ||
        fn.size != 128)
        Fail("chat_rpc_schema_mismatch");
    auto structure = Get<uintptr_t>(fn.parameters[0].address + 0x70);
    if (ObjectName(structure) != "ChatRpcData")
        Fail("chat_rpc_struct_mismatch");
    const std::map<std::string, std::pair<std::string, int>> expected = {
        {"Timestamp", {"UInt64Property", 0}}, {"CharacterStableId", {"StructProperty", 56}},
        {"targetStableId", {"StructProperty", 64}}, {"userName", {"StrProperty", 72}},
        {"Channel", {"StrProperty", 88}},       {"Message", {"StrProperty", 104}},
        {"generated", {"BoolProperty", 120}}};
    int matched = 0;
    for (auto &field : Fields(structure)) {
        auto found = expected.find(field.name);
        if (found == expected.end())
            continue;
        if (field.type != found->second.first || field.offset != found->second.second)
            Fail("chat_rpc_field_mismatch:" + field.name);
        ++matched;
    }
    if (matched != static_cast<int>(expected.size()))
        Fail("chat_rpc_fields_missing");
    chatFunction = fn.address;
}
// Delivers one chat line to one client through the game's own client RPC.
// Strings point at buffers owned here; RPC parameters are serialized during the call.
void SendChat(uintptr_t controller, const std::string &channel, const std::string &sender, const std::string &text) {
    if (GetCurrentThreadId() != gameThreadId || Get<DWORD>(gameThreadIdAddress) != gameThreadId)
        Fail("not_validated_game_thread");
    Ref(controller, true);
    RequireClass(controller, "ConanPlayerController");
    auto fn = FindFunction(Get<uintptr_t>(controller + 0x10), "ClientReceiveChatMessage");
    if ((fn.flags & (0x40u | 0x1000000u)) != (0x40u | 0x1000000u) || fn.size != 128 || fn.parameters.size() != 1 ||
        StructType(fn.parameters[0]) != "ChatRpcData" || !chatFunction)
        Fail("client_chat_rpc_schema_mismatch");
    auto wide = [](const std::string &value) {
        auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                                        nullptr, 0);
        if (!value.empty() && size <= 0)
            Fail("invalid_utf8_text");
        std::vector<wchar_t> result(static_cast<size_t>(size) + 1, L'\0');
        if (size)
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                                result.data(), size);
        return result;
    };
    auto name = wide(sender), room = wide(channel), body = wide(text);
    alignas(16) std::array<unsigned char, 128> frame{};
    auto put = [&](int offset, std::vector<wchar_t> &value) {
        auto data = reinterpret_cast<uintptr_t>(value.data());
        int count = static_cast<int>(value.size());
        memcpy(frame.data() + offset, &data, 8);
        memcpy(frame.data() + offset + 8, &count, 4);
        memcpy(frame.data() + offset + 12, &count, 4);
    };
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    uint64_t unix = ((static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime) - 116444736000000000ull) /
                    10000000ull;
    memcpy(frame.data(), &unix, 8);
    put(72, name);
    put(88, room);
    put(104, body);
    frame[120] = 1;
    originalEvent(reinterpret_cast<void *>(controller), reinterpret_cast<void *>(fn.address), frame.data());
}

std::vector<wchar_t> WideText(const std::string &value) {
    auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                                    nullptr, 0);
    if (!value.empty() && size <= 0)
        Fail("invalid_utf8_text");
    std::vector<wchar_t> result(static_cast<size_t>(size) + 1, L'\0');
    if (size)
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(),
                            size);
    return result;
}

// Game-owned FText. The game builds it (KismetTextLibrary.Conv_StringToText), so its text data is
// allocated and freed by the engine. FText is a ref-counted ITextData pointer plus flags. Nothing in the
// text data's vtable is called on assumption: AddRef, Release and GetSourceString are identified by their
// exact instruction bytes (which also give the counter and source-string offsets), the source string is
// read from memory, and an AddRef/Release round trip must move the counter 1 -> 2 -> 1. Release returns
// its new count through a hidden result pointer, so it is always given one. Any mismatch disables every
// caller instead of guessing.
struct TextFactory {
    bool checked{}, valid{};
    std::string failure;
    uintptr_t library{}, function{}, vtable{}, release{};
    int refOffset{-1};
} textFactory;
using AddRefMethod = void (*)(uintptr_t);
using ReleaseMethod = void *(*)(uintptr_t, uint32_t *);
bool InExecutableSection(uintptr_t pointer, bool executable) {
    return std::any_of(engine.sections.begin(), engine.sections.end(), [&](auto s) {
        return s.executable == executable && pointer >= s.address && pointer - s.address < s.size;
    });
}
uintptr_t TextMethodAt(uintptr_t vtable, int slot) {
    auto method = Get<uintptr_t>(vtable + 8 * slot);
    if (!InExecutableSection(method, true))
        Fail("text_method_outside_code");
    return method;
}
// Pattern bytes; -1 matches anything and -2 captures one byte into captured.
bool CodeMatches(uintptr_t code, std::initializer_list<int> pattern, int *captured = nullptr) {
    std::vector<unsigned char> bytes(pattern.size());
    if (!Read(code, bytes.data(), bytes.size()))
        return false;
    size_t i = 0;
    for (auto expected : pattern) {
        if (expected == -2 && captured)
            *captured = bytes[i];
        else if (expected >= 0 && bytes[i] != expected)
            return false;
        ++i;
    }
    return true;
}
class OwnedText {
  public:
    explicit OwnedText(const std::string &text);
    ~OwnedText();
    OwnedText(const OwnedText &) = delete;
    OwnedText &operator=(const OwnedText &) = delete;
    std::array<unsigned char, 16> bytes{};
    // Set after handing the text to something that keeps its own copy (SetCharacterName): our one
    // reference is then released whatever the count, as long as the count is still plausible.
    bool kept = false;
    uintptr_t Data() const { return *reinterpret_cast<const uintptr_t *>(bytes.data()); }
};
std::array<unsigned char, 16> BuildText(const std::string &text) {
    auto wide = WideText(text);
    alignas(16) std::array<unsigned char, 32> frame{};
    auto data = reinterpret_cast<uintptr_t>(wide.data());
    int count = static_cast<int>(wide.size());
    memcpy(frame.data(), &data, 8);
    memcpy(frame.data() + 8, &count, 4);
    memcpy(frame.data() + 12, &count, 4);
    originalEvent(reinterpret_cast<void *>(textFactory.library), reinterpret_cast<void *>(textFactory.function),
                  frame.data());
    std::array<unsigned char, 16> result{};
    memcpy(result.data(), frame.data() + 16, 16);
    if (!*reinterpret_cast<uintptr_t *>(result.data()))
        Fail("text_factory_returned_empty");
    return result;
}
std::wstring ReadFStringAt(uintptr_t address) {
    auto chars = Get<uintptr_t>(address);
    auto count = Get<int>(address + 8);
    if (count < 1 || count > 8192 || !chars)
        Fail("text_source_unreadable");
    std::wstring value(static_cast<size_t>(count - 1), L'\0');
    if (count > 1 && !Read(chars, value.data(), (count - 1) * sizeof(wchar_t)))
        Fail("text_source_unreadable");
    return value;
}
void ReleaseText(uintptr_t data) {
    uint32_t remaining{};
    reinterpret_cast<ReleaseMethod>(textFactory.release)(data, &remaining);
}
void ValidateTextFactory() {
    textFactory.checked = true;
    try {
        auto fn = FindFunction(Class("KismetTextLibrary"), "Conv_StringToText");
        if (!(fn.flags & 0x2000) || fn.size != 32 || fn.parameters.size() != 2 ||
            fn.parameters[0].type != "StrProperty" || fn.parameters[0].offset != 0 ||
            fn.parameters[1].type != "TextProperty" || fn.parameters[1].offset != 16 ||
            !(fn.parameters[1].flags & 0x400))
            Fail("text_factory_schema_mismatch");
        textFactory.library = Default("KismetTextLibrary");
        textFactory.function = fn.address;
        auto bytes = BuildText("ConanNative text probe");
        auto data = *reinterpret_cast<uintptr_t *>(bytes.data());
        auto vtable = Get<uintptr_t>(data);
        if (!InExecutableSection(vtable, false))
            Fail("text_vtable_outside_image");
        int refOffset = -1, releaseOffset = -1, sourceOffset = -1;
        auto addRef = TextMethodAt(vtable, 1), release = TextMethodAt(vtable, 2), source = TextMethodAt(vtable, 4);
        // AddRef: lock inc dword [rcx+N]; ret
        if (!CodeMatches(addRef, {0xF0, 0xFF, 0x41, -2, 0xC3}, &refOffset))
            Fail("text_addref_not_identified");
        // Release(this, result*): mov [rsp+8], rbx; push rdi; sub rsp, 20h; mov rdi, rdx; lea rax, [rcx+N]
        if (!CodeMatches(release, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48,
                                   0x8D, 0x41, -2},
                         &releaseOffset) ||
            releaseOffset != refOffset)
            Fail("text_release_not_identified");
        // GetSourceString: lea rax, [rcx+N]; ret
        if (!CodeMatches(source, {0x48, 0x8D, 0x41, -2, 0xC3}, &sourceOffset))
            Fail("text_source_accessor_not_identified");
        if (ReadFStringAt(data + sourceOffset) != L"ConanNative text probe")
            Fail("text_source_mismatch");
        if (Get<int>(data + refOffset) != 1)
            Fail("text_refcount_not_one");
        textFactory.release = release;
        reinterpret_cast<AddRefMethod>(addRef)(data);
        auto raised = Get<int>(data + refOffset);
        ReleaseText(data);
        if (raised != 2 || Get<int>(data + refOffset) != 1)
            Fail("text_refcount_round_trip_failed");
        // Our single reference: releasing it frees the probe through the engine's own path.
        ReleaseText(data);
        textFactory.vtable = vtable;
        textFactory.refOffset = refOffset;
        textFactory.valid = true;
        LogRuntime("Text factory validated: Conv_StringToText; refcount +" + std::to_string(refOffset) + ", source +" +
                   std::to_string(sourceOffset));
    } catch (const std::exception &e) {
        textFactory.failure = e.what();
        LogRuntime(std::string("Text factory disabled: ") + e.what());
    }
}
OwnedText::OwnedText(const std::string &text) {
    if (GetCurrentThreadId() != gameThreadId || Get<DWORD>(gameThreadIdAddress) != gameThreadId)
        Fail("not_validated_game_thread");
    if (!textFactory.checked)
        ValidateTextFactory();
    if (!textFactory.valid)
        Fail("text_factory_unavailable:" + textFactory.failure);
    bytes = BuildText(text);
    // A different text-data type was never validated; leave it to the engine rather than release it.
    if (Get<uintptr_t>(Data()) != textFactory.vtable) {
        bytes = {};
        Fail("text_data_type_changed");
    }
}
OwnedText::~OwnedText() {
    auto data = Data();
    if (!data)
        return;
    // Anything that kept a copy holds its own reference; only ours is released. A count other than 1
    // means something unexpected holds it, so it is left alone rather than freed under them.
    auto count = Get<int>(data + textFactory.refOffset);
    if (count == 1 || (kept && count > 1 && count < 1024))
        ReleaseText(data);
    else
        LogRuntime("Text left unreleased: unexpected reference count");
}
// Shows the game's rich message box on one client.
void SendMessageBox(uintptr_t controller, const std::string &title, const std::string &message) {
    Ref(controller, true);
    RequireClass(controller, "ConanPlayerController");
    auto fn = FindFunction(Get<uintptr_t>(controller + 0x10), "ClientShowRichMessageBox");
    if ((fn.flags & (0x40u | 0x1000000u)) != (0x40u | 0x1000000u) || fn.size != 32 || fn.parameters.size() != 2 ||
        fn.parameters[0].type != "TextProperty" || fn.parameters[0].offset != 0 ||
        fn.parameters[1].type != "TextProperty" || fn.parameters[1].offset != 16)
        Fail("client_message_box_schema_mismatch");
    OwnedText heading(title), body(message);
    alignas(16) std::array<unsigned char, 32> frame{};
    memcpy(frame.data(), heading.bytes.data(), 16);
    memcpy(frame.data() + 16, body.bytes.data(), 16);
    originalEvent(reinterpret_cast<void *>(controller), reinterpret_cast<void *>(fn.address), frame.data());
}
// The game's loot toast: the item's icon, name and quantity on the player's HUD.

// Read-only world observation. Discovery scans the registry on a pipe worker and is
// cached; the game thread revalidates each target by registry slot, pointer and class.
struct Target {
    int index{};
    uintptr_t object{}, klass{};
};
struct WorldKind {
    const char *name;
    std::vector<std::string> classes, fields;
    // Optional component filter: classFilter's instances must have component.member named requiredName.
    const char *classFilter, *component, *member, *requiredName;
};
uintptr_t ResolveTarget(const Target &target) {
    auto objects = CurrentObjects();
    auto item = ItemAddress(objects, target.index);
    if (!item || Get<uintptr_t>(item + objects.objectOffset) != target.object || (Get<uint32_t>(item + 4) & 0x10200000) ||
        Get<int>(target.object + 0xc) != target.index || Get<uintptr_t>(target.object + 0x10) != target.klass)
        Fail("stale_world_target");
    return target.object;
}
std::vector<unsigned char> FunctionCode(uintptr_t function) {
    DWORD64 base{};
    auto unwind = RtlLookupFunctionEntry(function, &base, nullptr);
    if (!unwind || base != engine.imageBase || base + unwind->BeginAddress != function ||
        unwind->EndAddress <= unwind->BeginAddress)
        Fail("native_function_boundary_not_validated");
    auto size = unwind->EndAddress - unwind->BeginAddress;
    if (size > 4096)
        Fail("native_function_too_large");
    std::vector<unsigned char> code(size + 16);
    if (!Read(function, code.data(), size))
        Fail("native_code_unreadable");
    return code;
}

// Liu Fei's Corrupting Curse multiplies its target's melee and ranged damage by (1 - D) when it
// starts but by (1 + D) when it clears, so every curse leaves (1 - D*D) behind until death.
// Just before the clear event D is set to the value whose (1 + D) is the exact inverse of the
// start factor, then restored, so the curse weakens by the full (1 - D) while active and the
// clear leaves nothing behind. A clear with no observed start is left alone.
// ConanCore.curse-fix-off beside the DLLs disables the patch but keeps the measurements.
constexpr const char *curseClassName = "BP_AC_Buff_Perk_LiuFei_CorruptingCurse_C";
constexpr int buffModifierSlot = 7; // EStatModifierID::BUFF
uint32_t buffStartName{}, buffClearedName{};
uintptr_t curseStart{}, curseCleared{};
std::unordered_set<uintptr_t> otherBuffEvents;
struct ActiveCurse {
    int balance = 0;
    float startFactor = 0; // (1 - D) the start event applied; 0 when the patch was off at start
    double restoreValue = 0;
    bool patchedClear = false;
};
std::unordered_map<uintptr_t, ActiveCurse> activeCurses; // game thread only
std::atomic<bool> curseFixOff{false};
std::atomic<uint64_t> curseStarts{0}, curseClears{0}, cursePatched{0}, curseRestarts{0}, curseErrors{0};
std::mutex curseMutex;
std::deque<Json> curseSamples;

// 1 for the curse's start event, 2 for its clear event, otherwise 0. Called for every ProcessEvent,
// so anything that is not a buff start/clear leaves after one name comparison.
int CurseEvent(uintptr_t function) {
    auto name = *reinterpret_cast<const uint32_t *>(function + 0x18);
    if (!buffStartName || (name != buffStartName && name != buffClearedName))
        return 0;
    if (function == curseStart)
        return 1;
    if (function == curseCleared)
        return 2;
    if (otherBuffEvents.count(function))
        return 0;
    if (ObjectName(Get<uintptr_t>(function + 0x20)) != curseClassName) {
        otherBuffEvents.insert(function);
        return 0;
    }
    (name == buffStartName ? curseStart : curseCleared) = function;
    LogRuntime(std::string("Corrupting Curse ") + (name == buffStartName ? "start" : "clear") + " event resolved");
    return name == buffStartName ? 1 : 2;
}
double &CurseDebuffValue(uintptr_t buff) {
    auto field = Member(buff, "DamageModifierDebuffValue");
    if (field.type != "DoubleProperty" || field.size != 8 || field.arrayDim != 1)
        Fail("curse_schema_mismatch");
    return *reinterpret_cast<double *>(buff + field.offset);
}
void BeforeCurseEvent(uintptr_t buff, int event) {
    if (event == 1) {
        auto &curse = activeCurses[buff];
        curse.startFactor = curseFixOff ? 0.0f : static_cast<float>(1.0 - CurseDebuffValue(buff));
        return;
    }
    auto found = activeCurses.find(buff);
    if (found == activeCurses.end() || found->second.balance <= 0 || found->second.startFactor <= 0)
        return;
    auto &value = CurseDebuffValue(buff);
    found->second.restoreValue = value;
    found->second.patchedClear = true;
    value = 1.0 / found->second.startFactor - 1.0;
    ++cursePatched;
}
// The owner's modifier totals in the shared BUFF slot. GetFloatStatModification has true out
// parameters, which Invoke refuses, so its frame is built here against the checked layout.
std::pair<float, float> BuffSlot(uintptr_t character, int stat) {
    auto fn = FindFunction(Get<uintptr_t>(character + 0x10), "GetFloatStatModification");
    const std::pair<const char *, int> layout[] = {
        {"statID", 0}, {"modifierID", 1}, {"totalMultiplier", 4}, {"totalAdder", 8}};
    if (fn.parameters.size() != 4 || fn.size > 64)
        Fail("stat_modification_schema_mismatch");
    for (size_t i = 0; i < 4; ++i)
        if (fn.parameters[i].name != layout[i].first || fn.parameters[i].offset != layout[i].second)
            Fail("stat_modification_schema_mismatch");
    alignas(16) std::array<unsigned char, 64> frame{};
    frame[0] = static_cast<unsigned char>(stat);
    frame[1] = buffModifierSlot;
    originalEvent(reinterpret_cast<void *>(character), reinterpret_cast<void *>(fn.address), frame.data());
    std::pair<float, float> totals;
    memcpy(&totals.first, frame.data() + 4, 4);
    memcpy(&totals.second, frame.data() + 8, 4);
    return totals;
}
void AfterCurseEvent(uintptr_t buff, int event) {
    auto &curse = activeCurses[buff];
    if (curse.patchedClear) {
        CurseDebuffValue(buff) = curse.restoreValue;
        curse.patchedClear = false;
    }
    if (event == 1) {
        ++curseStarts;
        if (++curse.balance > 1)
            ++curseRestarts;
    } else {
        ++curseClears;
        --curse.balance;
    }
    auto balance = curse.balance;
    if (balance <= 0 || activeCurses.size() > 4096)
        activeCurses.erase(buff);
    Json sample = {{"at", UtcNow()}, {"event", event == 1 ? "start" : "clear"}, {"balance", balance}};
    sample["damageModifierDebuffValue"] = CurseDebuffValue(buff);
    auto owner = Return<uintptr_t>(Invoke(buff, "GetOwner", {}, "ObjectProperty", 8, true));
    if (owner && ClassIs(Get<uintptr_t>(owner + 0x10), Class("ConanCharacter"))) {
        auto melee = BuffSlot(owner, 4), ranged = BuffSlot(owner, 5), strength = BuffSlot(owner, 27);
        sample["owner"] = ObjectName(owner);
        sample["buffSlot"] = {{"meleeMultiplier", melee.first},
                              {"rangedMultiplier", ranged.first},
                              {"strWeaponAdder", strength.second}};
    }
    std::lock_guard<std::mutex> lock(curseMutex);
    curseSamples.push_back(std::move(sample));
    if (curseSamples.size() > 64)
        curseSamples.pop_front();
}
uint32_t buffTickName{};
constexpr const char *liuFeiClassName = "PersistentHumanoidNPC_Sorcerer_Companion_C";
// Liu Fei curses whatever she damages (StartCorruptingCurse is bound to her SignalOnDamageDelivered),
// and damage-over-time ticks are credited to her too. The curse's own 5-damage tick, or a Demoniac
// Presence tick, therefore re-applies the curse every second and its 20 s timer never runs out.
// Calls to StartCorruptingCurse made while a buff tick is running are skipped; real hits still curse.
std::atomic<uint64_t> curseSelfRefreshBlocked{0};
uintptr_t startCorruptingCurse{};
std::unordered_set<uintptr_t> otherTickNestedFunctions;
bool IsCurseOnHit(uintptr_t function) {
    if (function == startCorruptingCurse)
        return true;
    if (startCorruptingCurse || otherTickNestedFunctions.count(function))
        return false;
    if (ObjectName(function) != "StartCorruptingCurse" ||
        ObjectName(Get<uintptr_t>(function + 0x20)) != liuFeiClassName) {
        if (otherTickNestedFunctions.size() < 4096)
            otherTickNestedFunctions.insert(function);
        return false;
    }
    startCorruptingCurse = function;
    LogRuntime("Corrupting Curse on-hit event resolved");
    return true;
}

// Bodies in someone else's land claim. Raiders kill themselves inside a base so their bodies block
// rebuilding there. A player body whose death spot is claimed by anyone other than that player or their
// clan lasts at most 10 minutes, and only the player's newest such body is kept. Older ones are removed
// with K2_DestroyActor, the same AActor::Destroy the game's own CorpsesPerPlayer limit uses. Bodies in
// the open or in the player's own or clan's claim keep the server settings.
// ConanCore.claim-corpse-off beside the DLLs turns it off.
std::atomic<float> claimCorpseLifeSpan{600};
constexpr uint64_t claimCorpseDelayMs = 1500; // the body settles where it fell before its spot is checked
using RegisterCorpse = void (*)(void *, const int64_t *, void *);
RegisterCorpse originalRegisterCorpse{};
uintptr_t registerCorpseCode{};
using ClaimOwnerAt = uintptr_t *(*)(uintptr_t, uintptr_t *, const Vector3 *);
ClaimOwnerAt claimOwnerAt{};
struct ArenaBox {
    double minX, maxX, minY, maxY, minZ, maxZ;
};
// Areas where the rule never applies, from ExemptArea1..ExemptArea20 in the ini (undocumented, unsupported).
std::mutex arenaMutex;
std::vector<ArenaBox> arenaBoxes;
bool InArena(const Vector3 &at) {
    std::lock_guard<std::mutex> lock(arenaMutex);
    for (auto &box : arenaBoxes)
        if (at.x >= box.minX && at.x <= box.maxX && at.y >= box.minY && at.y <= box.maxY && at.z >= box.minZ &&
            at.z <= box.maxZ)
            return true;
    return false;
}
std::atomic<uint64_t> claimCorpseArena{0};
// A dead player has no character until they respawn, and the own-claim test needs one.
constexpr uint64_t claimCorpseRespawnWaitMs = 300000;
struct PendingCorpse {
    Handle corpse;
    uint64_t at, registered;
};
std::deque<PendingCorpse> pendingCorpses;         // game thread only
std::unordered_map<int64_t, Handle> claimCorpses; // each character's newest body in another's claim; game thread only
std::atomic<bool> claimCorpseOff{false};
std::atomic<uint64_t> claimCorpseSeen{0}, claimCorpseOpen{0}, claimCorpseOwnClaim{0}, claimCorpseCut{0},
    claimCorpseRemoved{0}, claimCorpseErrors{0};
std::mutex claimCorpseMutex;
std::deque<Json> claimCorpseSamples;

void RegisterCorpseHook(void *gameMode, const int64_t *owner, void *corpse) {
    originalRegisterCorpse(gameMode, owner, corpse);
    if (!enabled || claimCorpseOff || !corpse || GetCurrentThreadId() != gameThreadId)
        return;
    try {
        if (pendingCorpses.size() < 256)
            pendingCorpses.push_back({Ref(reinterpret_cast<uintptr_t>(corpse)), GetTickCount64(), GetTickCount64()});
    } catch (const std::exception &e) {
        if (++claimCorpseErrors <= 5)
            LogRuntime(std::string("Claim body rule could not queue a body: ") + e.what());
    }
}
// A reflected native function's thunk ends by calling the function itself, then restores rbx.
uintptr_t ThunkTarget(const std::string &className, const std::string &function) {
    auto thunk = Get<uintptr_t>(FindFunction(Class(className), function).address + 0xd8);
    std::array<unsigned char, 0x180> code{};
    if (!InExecutableSection(thunk, true) || !Read(thunk, code.data(), code.size()))
        Fail("thunk_unreadable:" + function);
    for (size_t i = 0; i + 9 <= code.size(); ++i)
        if (code[i] == 0xe8 && code[i + 5] == 0x48 && code[i + 6] == 0x8b && code[i + 7] == 0x5c &&
            code[i + 8] == 0x24) {
            int32_t relative{};
            memcpy(&relative, &code[i + 1], 4);
            auto target = thunk + i + 5 + relative;
            if (!InExecutableSection(target, true))
                Fail("thunk_target_outside_code:" + function);
            return target;
        }
    Fail("thunk_target_not_found:" + function);
}
bool CodeHasDisplacement(uintptr_t code, size_t length, int32_t displacement) {
    std::vector<unsigned char> bytes(length);
    if (!Read(code, bytes.data(), length))
        return false;
    for (size_t i = 0; i + 4 <= length; ++i)
        if (!memcmp(&bytes[i], &displacement, 4))
            return true;
    return false;
}
// Resolves both native pieces from reflection and checks each against the reflected layout it reads,
// so a game update that moves either one leaves the rule off instead of calling the wrong code.
void ArmClaimCorpseRule() {
    // RegisterNewCorpse(owner, corpse) is what enforces CorpsesPerPlayer, so it reads that setting.
    registerCorpseCode = ThunkTarget("ConanGameMode", "RegisterNewCorpseStableId");
    if (!CodeHasDisplacement(registerCorpseCode, 0x400, Member(Default("ServerSettings"), "CorpsesPerPlayer").offset))
        Fail("register_corpse_code_mismatch");
    // HasLandClaimAtLocation asks the land claim for the owner of the cell at a location, then compares
    // it with the character's own. That lookup is the call right before `cmp [rsp+40h], rbx; sete al`.
    auto hasClaim = ThunkTarget("ConanCharacter", "HasLandClaimAtLocation");
    std::array<unsigned char, 0x180> code{};
    if (!Read(hasClaim, code.data(), code.size()))
        Fail("land_claim_code_unreadable");
    static const unsigned char compare[] = {0x48, 0x39, 0x5c, 0x24, 0x40, 0x0f, 0x94, 0xc0};
    uintptr_t lookup = 0;
    for (size_t i = 0; i + 5 + sizeof(compare) <= code.size() && !lookup; ++i)
        if (code[i] == 0xe8 && !memcmp(&code[i + 5], compare, sizeof(compare))) {
            int32_t relative{};
            memcpy(&relative, &code[i + 1], 4);
            lookup = hasClaim + i + 5 + relative;
        }
    auto claim = Default("LandClaim");
    auto scaledCellSize = Member(claim, "ScaledCellSize"), cells = Member(claim, "Cells");
    unsigned char start[8]{};
    if (!lookup || !InExecutableSection(lookup, true) || !Read(lookup, start, sizeof(start)) ||
        memcmp(start, "\x66\x0f\x6e\x81", 4) || memcmp(start + 4, &scaledCellSize.offset, 4) ||
        scaledCellSize.type != "IntProperty" || cells.type != "MapProperty" ||
        !CodeHasDisplacement(lookup, 0xd0, cells.offset))
        Fail("land_claim_lookup_mismatch");
    claimOwnerAt = reinterpret_cast<ClaimOwnerAt>(lookup);
}
uintptr_t OnlineCharacter(int64_t characterId) {
    for (auto state : PlayerStates()) {
        auto pawn = PointerMember(state, "PawnPrivate");
        if (pawn && ClassIs(Get<uintptr_t>(pawn + 0x10), Class("ConanCharacter")) &&
            StableIdMember(pawn, "CharacterStableId") == characterId)
            return pawn;
    }
    return 0;
}
// False while the body's owner has not respawned yet, so it is checked again later.
bool CheckClaimCorpse(uintptr_t corpse, bool waitedOut) {
    auto character = StableIdMember(corpse, "DeadPlayerStableId");
    if (!character)
        return true;
    auto at = Location(corpse, true);
    if (InArena(at)) {
        ++claimCorpseSeen;
        ++claimCorpseArena;
        return true;
    }
    auto system = Default("LandClaimSystem");
    auto landClaim = Return<uintptr_t>(Invoke(system, "GetLandClaim",
                                              {{"WorldContextObject", Object(corpse)},
                                               {"Channel", EnumArgument(system, "GetLandClaim", "Channel", "Building")}},
                                              "ObjectProperty", 8, true));
    if (!landClaim)
        Fail("land_claim_unavailable");
    RequireClass(landClaim, "LandClaim");
    uintptr_t owner = 0;
    claimOwnerAt(landClaim, &owner, &at);
    Json sample = {{"at", UtcNow()}, {"character", std::to_string(character)}, {"location", VectorJson(at)}};
    if (!owner) {
        ++claimCorpseSeen;
        ++claimCorpseOpen;
        return true;
    }
    // The game's own test: is this spot claimed by the character's clan, or by them when clanless?
    auto pawn = OnlineCharacter(character);
    if (!pawn && !waitedOut)
        return false;
    ++claimCorpseSeen;
    if (pawn && Return<bool>(Invoke(pawn, "HasLandClaimAtLocation", {{"Location", Triple("Vector", at)}},
                                    "BoolProperty", 1, true))) {
        ++claimCorpseOwnClaim;
        sample["result"] = "own_claim";
    } else {
        auto remaining = Return<float>(Invoke(corpse, "GetLifeSpan", {}, "FloatProperty", 4, true));
        if (remaining <= 0 || remaining > claimCorpseLifeSpan.load()) {
            Invoke(corpse, "SetLifeSpan", {{"InLifespan", Float(claimCorpseLifeSpan.load())}}, "", 0, true);
            ++claimCorpseCut;
        }
        sample["result"] = pawn ? "other_claim" : "other_claim_owner_not_respawned";
        sample["lifeSpanBefore"] = remaining;
        auto previous = claimCorpses.find(character);
        if (previous != claimCorpses.end())
            try {
                auto old = Resolve(previous->second);
                if (old != corpse) {
                    sample["removedLocation"] = VectorJson(Location(old, true));
                    Invoke(old, "K2_DestroyActor", {}, "", 0, true);
                    ++claimCorpseRemoved;
                }
            } catch (const std::exception &) {
                // Already gone: looted to nothing, expired or removed by the game.
            }
        claimCorpses[character] = Ref(corpse);
        if (claimCorpses.size() > 4096)
            claimCorpses.clear();
    }
    std::lock_guard<std::mutex> lock(claimCorpseMutex);
    claimCorpseSamples.push_back(std::move(sample));
    if (claimCorpseSamples.size() > 32)
        claimCorpseSamples.pop_front();
    return true;
}
void ClaimCorpseTick() {
    auto now = GetTickCount64();
    while (!pendingCorpses.empty() && now - pendingCorpses.front().at >= claimCorpseDelayMs) {
        auto pending = pendingCorpses.front();
        pendingCorpses.pop_front();
        if (claimCorpseOff)
            continue;
        try {
            if (!CheckClaimCorpse(Resolve(pending.corpse), now - pending.registered >= claimCorpseRespawnWaitMs)) {
                pending.at = now;
                pendingCorpses.push_back(pending);
            }
        } catch (const std::exception &e) {
            if (++claimCorpseErrors <= 5)
                LogRuntime(std::string("Claim body rule failed: ") + e.what());
        }
    }
}

// BattlEye kick guard. In the Akhamet build (26552396, 13 November 2026) the game's BattlEye kick callback
// finds the world through a cached game-instance pointer, and a dedicated server never sets that pointer. Every
// BattlEye kick therefore crashed the server: an access violation reading 0x30 in UGameInstance::GetWorld.
// Production crashed 17 times in two hours on 13 November, each time on a "Query Timeout" kick. The guard hooks
// the callback. When the pointer is null, it points it at the live game instance while the callback runs, so
// the game kicks the player the way it was designed to, then sets the pointer back to null. If the game
// instance can't be validated, the kick is skipped and the player stays connected, instead of the server
// crashing. ConanCore.battleye-kick-guard-off beside the DLLs turns the substitution off, so the original
// runs unchanged.
using BattlEyeKick = void (*)(int, const char *);
using GameInstanceWorld = uintptr_t (*)(uintptr_t);
BattlEyeKick originalBattlEyeKick{};
GameInstanceWorld gameInstanceWorld{};
uintptr_t battlEyeKickCode{}, battlEyeInstanceSlot{};
int32_t worldGameModeOffset{}, gameModeSessionOffset{};
std::mutex battlEyeInstanceMutex; // the game thread only try-locks it
std::optional<Handle> battlEyeInstance;
std::atomic<bool> battlEyeKickGuardOff{false};
std::atomic<bool> buildingCheckOff{false}; // startup building check, set from the ini
// RCON command groups, set from the ini: cpsi itself, and the groups that change things (off by default).
std::atomic<bool> rconCommandsOff{false}, rconPlayerHelpOn{false}, rconQuestFixesOn{false}, rconItemsOn{false},
    rconEditsOn{false};
// Player chat commands ([ChatCommands]): off as a whole until enabled; each command can be turned off.
std::atomic<uint64_t> chatCommandsRun{0}, chatCommandErrors{0};
using FullIntSetter = void (*)(void *, int, int, bool, bool);
FullIntSetter fullIntSetter{}; // the protected int-stat setter, for !transmog (see DiscoverAuthoritySetter)
std::atomic<bool> chatCommandsOn{false}, chatHelpOn{true}, chatTransmogOn{true}, chatOpenCachesOn{true},
    chatShowCommands{true};
std::atomic<uint64_t> battlEyeKicks{0}, battlEyeKicksGuarded{0}, battlEyeKicksSkipped{0}, battlEyeKicksPassed{0};
std::mutex battlEyeKickMutex;
std::deque<Json> battlEyeKickSamples;
// Kick notice. The client shows only "Connection lost" when kicked, so a BattlEye kick first shows the player a
// message box with the reason, and the kick itself follows battlEyeKickDelayMs later. Only kicks that come from
// the BattlEye callback are held. The held kick keeps the player controller as a handle, so if the player
// leaves first, nothing else is kicked. ConanCore.battleye-kick-notice-off makes kicks immediate again.
using KickPlayerFn = bool (*)(void *, void *, const void *);
KickPlayerFn originalKickPlayer{};

int32_t sessionKickSlot{};
constexpr uint64_t battlEyeKickDelayMs = 3000;
bool inBattlEyeKick = false;    // game thread only
std::string battlEyeKickReason; // game thread only
struct HeldKick {
    Handle session, controller;
    std::string reason;
    uint64_t at;
};
std::deque<HeldKick> heldKicks; // game thread only
std::atomic<bool> battlEyeKickNoticeOff{false};
std::atomic<uint64_t> battlEyeKickNotices{0}, battlEyeHeldKicksDone{0}, battlEyeHeldKicksDropped{0};

// Every match of pattern in the image's sections of the given kind.
std::vector<uintptr_t> FindInSections(const std::vector<unsigned char> &pattern, bool executable) {
    std::vector<uintptr_t> found;
    for (auto section : engine.sections) {
        if (section.executable != executable)
            continue;
        std::vector<unsigned char> bytes(section.size);
        if (!Read(section.address, bytes.data(), bytes.size()))
            continue;
        for (auto at = bytes.begin();;) {
            at = std::search(at, bytes.end(), pattern.begin(), pattern.end());
            if (at == bytes.end())
                break;
            found.push_back(section.address + static_cast<uintptr_t>(at - bytes.begin()));
            ++at;
        }
    }
    return found;
}
// rip-relative `lea rcx, [target]` instructions in code.
std::vector<uintptr_t> LeaRcxTo(uintptr_t target) {
    std::vector<uintptr_t> found;
    for (auto section : engine.sections) {
        if (!section.executable)
            continue;
        std::vector<unsigned char> code(section.size);
        if (!Read(section.address, code.data(), code.size()))
            continue;
        for (size_t i = 0; i + 7 <= code.size(); ++i) {
            if (code[i] != 0x48 || code[i + 1] != 0x8d || code[i + 2] != 0x0d)
                continue;
            int32_t displacement{};
            memcpy(&displacement, &code[i + 3], 4);
            if (section.address + i + 7 + displacement == target)
                found.push_back(section.address + i);
        }
    }
    return found;
}
bool InWritableData(uintptr_t pointer) {
    return std::any_of(engine.sections.begin(), engine.sections.end(), [&](auto s) {
        return !s.executable && s.writable && pointer >= s.address && pointer - s.address < s.size;
    });
}
// The callback is found from its own log line ("BattlEye kicked the player %d because: %s"), then every piece
// it relies on is checked against the code, so a game update that changes it leaves the guard off.
void ArmBattlEyeKickGuard() {
    const std::wstring text = L"BattlEyeServer: BattlEye kicked the player %d because: %s";
    std::vector<unsigned char> pattern(reinterpret_cast<const unsigned char *>(text.c_str()),
                                       reinterpret_cast<const unsigned char *>(text.c_str()) +
                                           (text.size() + 1) * sizeof(wchar_t));
    auto strings = FindInSections(pattern, false);
    if (strings.size() != 1)
        Fail("battleye_kick_text_matches:" + std::to_string(strings.size()));
    // The log call passes a static record whose first field points at the format text.
    std::vector<unsigned char> pointer(8);
    memcpy(pointer.data(), &strings[0], 8);
    std::set<uintptr_t> functions;
    for (auto record : FindInSections(pointer, false))
        for (auto lea : LeaRcxTo(record)) {
            DWORD64 base{};
            if (auto entry = RtlLookupFunctionEntry(lea, &base, nullptr); entry && base == engine.imageBase)
                functions.insert(base + entry->BeginAddress);
        }
    if (functions.size() != 1)
        Fail("battleye_kick_callback_matches:" + std::to_string(functions.size()));
    auto callback = *functions.begin();
    auto code = FunctionCode(callback);
    // (int player, const char *reason). Up to 27042000: mov [rsp+18h], rbx; mov [rsp+20h], rbp; push rsi;
    // push rdi; push r14. From 27294868 (CL 2202513) rbp and rsi swap: mov [rsp+20h], rsi; push rbp; ...
    static const unsigned char prologues[][14] = {
        {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x6c, 0x24, 0x20, 0x56, 0x57, 0x41, 0x56},
        {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x55, 0x57, 0x41, 0x56}};
    bool prologueKnown = false;
    for (const auto &prologue : prologues)
        prologueKnown |= code.size() >= sizeof(prologue) && !memcmp(code.data(), prologue, sizeof(prologue));
    if (!prologueKnown)
        Fail("battleye_kick_prologue_mismatch");
    // mov rcx, [slot]; call GetWorld; mov rcx, [rax + AuthorityGameMode]; mov r14, [rcx + GameSession]
    size_t site = 0, sites = 0;
    for (size_t i = 0; i + 26 <= code.size(); ++i)
        if (code[i] == 0x48 && code[i + 1] == 0x8b && code[i + 2] == 0x0d && code[i + 7] == 0xe8 &&
            code[i + 12] == 0x48 && code[i + 13] == 0x8b && code[i + 14] == 0x88 && code[i + 19] == 0x4c &&
            code[i + 20] == 0x8b && code[i + 21] == 0xb1) {
            site = i;
            ++sites;
        }
    if (sites != 1)
        Fail("battleye_kick_world_lookup_matches:" + std::to_string(sites));
    int32_t slotDisplacement{}, callDisplacement{};
    memcpy(&slotDisplacement, &code[site + 3], 4);
    memcpy(&callDisplacement, &code[site + 8], 4);
    memcpy(&worldGameModeOffset, &code[site + 15], 4);
    memcpy(&gameModeSessionOffset, &code[site + 22], 4);
    auto slot = callback + site + 7 + slotDisplacement;
    auto getter = callback + site + 12 + callDisplacement;
    if (!InWritableData(slot))
        Fail("battleye_kick_slot_not_data");
    // GetWorld: mov rax, [rcx+30h]; test rax, rax; jz; mov rax, [rax+2C0h]; ret. It doesn't check rcx itself.
    if (!CodeMatches(getter, {0x48, 0x8b, 0x41, -1, 0x48, 0x85, 0xc0, 0x74, -1, 0x48, 0x8b, 0x80, -1, -1, -1, -1,
                              0xc3}))
        Fail("battleye_kick_get_world_mismatch");
    if (worldGameModeOffset <= 0 || worldGameModeOffset > 0x2000 || gameModeSessionOffset <= 0 ||
        gameModeSessionOffset > 0x2000)
        Fail("battleye_kick_offsets_out_of_range");
    // Both kick paths call GameSession->KickPlayer(controller, reason) through the same vtable slot:
    // mov rcx, [r14]; mov rbx, [rcx + slot]  and  mov rdx, [rdi]; mov rbx, [rdx + slot].
    std::set<int32_t> kickSlots;
    for (size_t i = 0; i + 10 <= code.size(); ++i)
        if ((code[i] == 0x49 && code[i + 1] == 0x8b && code[i + 2] == 0x0e && code[i + 3] == 0x48 &&
             code[i + 4] == 0x8b && code[i + 5] == 0x99) ||
            (code[i] == 0x48 && code[i + 1] == 0x8b && code[i + 2] == 0x17 && code[i + 3] == 0x48 &&
             code[i + 4] == 0x8b && code[i + 5] == 0x9a)) {
            int32_t kickSlot{};
            memcpy(&kickSlot, &code[i + 6], 4);
            kickSlots.insert(kickSlot);
        }
    if (kickSlots.size() == 1 && *kickSlots.begin() > 0 && *kickSlots.begin() < 0x2000 && *kickSlots.begin() % 8 == 0)
        sessionKickSlot = *kickSlots.begin();
    else
        LogRuntime("BattlEye kick notice disabled: KickPlayer slot not found (" + std::to_string(kickSlots.size()) +
                   " candidates)");
    battlEyeInstanceSlot = slot;
    gameInstanceWorld = reinterpret_cast<GameInstanceWorld>(getter);
    battlEyeKickCode = callback;
    LogRuntime("BattlEye kick callback found: rva=" + std::to_string(callback - engine.imageBase) +
               " slotRva=" + std::to_string(slot - engine.imageBase) + " slotSet=" +
               (Get<uintptr_t>(slot) ? "yes" : "no"));
}
// The one function whose static log record points at text (narrow, NUL-terminated), as its unwind entry start.
// Worker thread: keeps a handle to the live game instance for the hook to revalidate.
void RefreshBattlEyeInstance() {
    {
        std::lock_guard<std::mutex> lock(battlEyeInstanceMutex);
        if (battlEyeInstance)
            try {
                Resolve(*battlEyeInstance);
                return;
            } catch (...) {
            }
    }
    auto found = FindLive("GameInstance", 4);
    std::lock_guard<std::mutex> lock(battlEyeInstanceMutex);
    if (found.size() == 1)
        battlEyeInstance = found[0];
    else
        battlEyeInstance.reset();
}
uintptr_t ValidatedBattlEyeInstance(uintptr_t *gameSession = nullptr);
bool KickPlayerHook(void *session, void *controller, const void *reason);
// Worker thread: logs once that everything a guarded kick reads is in place, then hooks the game session's
// KickPlayer for the kick notice.
void ReportBattlEyeGuardReady() {
    static bool reported = false, failureReported = false;
    if (reported)
        return;
    try {
        uintptr_t gameSession = 0;
        ValidatedBattlEyeInstance(&gameSession);
        reported = true;
        LogRuntime("BattlEye kick guard ready: game instance > world > ConanGameMode > GameSession validated");
        if (sessionKickSlot) {
            auto kick = Get<uintptr_t>(Get<uintptr_t>(gameSession) + sessionKickSlot);
            if (!InExecutableSection(kick, true))
                LogRuntime("BattlEye kick notice disabled: KickPlayer outside code");
            else if (MH_CreateHook(reinterpret_cast<void *>(kick), reinterpret_cast<void *>(&KickPlayerHook),
                                   reinterpret_cast<void **>(&originalKickPlayer)) != MH_OK ||
                     MH_EnableHook(reinterpret_cast<void *>(kick)) != MH_OK) {
                originalKickPlayer = nullptr;
                LogRuntime("BattlEye kick notice disabled: KickPlayer hook failed");
            } else {

                LogRuntime("BattlEye kick notice armed: KickPlayer rva=" + std::to_string(kick - engine.imageBase) +
                           ", kicks held " + std::to_string(battlEyeKickDelayMs) + " ms");
            }
        }
    } catch (const std::exception &e) {
        if (!failureReported) {
            failureReported = true;
            LogRuntime(std::string("BattlEye kick guard not ready yet: ") + e.what());
        }
    }
}
// Game thread: the live game instance, only if the world it gives has our game mode and a game session,
// which is everything the callback reads from it.
uintptr_t ValidatedBattlEyeInstance(uintptr_t *gameSessionOut) {
    std::optional<Handle> handle;
    {
        std::unique_lock<std::mutex> lock(battlEyeInstanceMutex, std::try_to_lock);
        if (!lock.owns_lock())
            Fail("game_instance_lookup_busy");
        handle = battlEyeInstance;
    }
    if (!handle)
        Fail("game_instance_not_found");
    auto instance = Resolve(*handle);
    RequireClass(instance, "GameInstance");
    auto world = gameInstanceWorld(instance);
    if (!world)
        Fail("game_instance_has_no_world");
    RequireClass(world, "World");
    auto mode = Get<uintptr_t>(world + worldGameModeOffset);
    if (!mode)
        Fail("world_has_no_game_mode");
    RequireClass(mode, "ConanGameMode");
    auto gameSession = Get<uintptr_t>(mode + gameModeSessionOffset);
    if (!gameSession)
        Fail("game_mode_has_no_session");
    RequireClass(gameSession, "GameSession");
    if (gameSessionOut)
        *gameSessionOut = gameSession;
    return instance;
}
void RecordBattlEyeKick(int player, const std::string &reason, const std::string &outcome) {
    LogRuntime("BattlEye kick of player " + std::to_string(player) + " (" + reason + "): " + outcome);
    std::lock_guard<std::mutex> lock(battlEyeKickMutex);
    battlEyeKickSamples.push_back({{"atUtcMs", static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::system_clock::now().time_since_epoch())
                                                   .count())},
                                   {"player", player},
                                   {"reason", reason},
                                   {"outcome", outcome}});
    if (battlEyeKickSamples.size() > 32)
        battlEyeKickSamples.pop_front();
}
// Runs the original callback with KickPlayer told that this kick came from BattlEye.
void RunBattlEyeKick(int player, const char *reason, const std::string &why) {
    bool gameThread = GetCurrentThreadId() == gameThreadId;
    if (gameThread) {
        inBattlEyeKick = true;
        battlEyeKickReason = why;
    }
    originalBattlEyeKick(player, reason);
    if (gameThread)
        inBattlEyeKick = false;
}
void BattlEyeKickHook(int player, const char *reason) {
    ++battlEyeKicks;
    std::string why;
    if (reason)
        why.assign(reason, strnlen(reason, 160));
    auto slot = reinterpret_cast<volatile uintptr_t *>(battlEyeInstanceSlot);
    if (battlEyeKickGuardOff || *slot) {
        ++battlEyeKicksPassed;
        RecordBattlEyeKick(player, why, battlEyeKickGuardOff ? "guard off, original ran" : "slot set, original ran");
        RunBattlEyeKick(player, reason, why);
        return;
    }
    uintptr_t instance = 0;
    std::string problem;
    try {
        if (GetCurrentThreadId() != gameThreadId)
            Fail("not_game_thread");
        instance = ValidatedBattlEyeInstance();
    } catch (const std::exception &e) {
        problem = e.what();
    }
    if (!instance) {
        ++battlEyeKicksSkipped;
        RecordBattlEyeKick(player, why, "skipped to avoid the crash, player not kicked: " + problem);
        return;
    }
    ++battlEyeKicksGuarded;
    *slot = instance;
    RunBattlEyeKick(player, reason, why);
    *slot = 0;
    RecordBattlEyeKick(player, why, "kicked through the live game instance");
}
std::string BattlEyeKickNotice(const std::string &reason) {
    std::string text;
    if (reason.find("Query Timeout") != std::string::npos || reason.find("not responding") != std::string::npos)
        text = "BattlEye on your PC stopped answering the server (" + reason +
               ").\n\nRestarting the game usually fixes this. If it keeps happening:\n"
               "- Update or reinstall BattlEye: close the game, open the Conan Exiles install folder, go to "
               "ConanSandbox\\Binaries\\Win64\\BattlEye, run Uninstall_BattlEye.bat and then Install_BattlEye.bat\n"
               "- Verify the game files in Steam\n"
               "- Check that your firewall or antivirus isn't blocking BattlEye";
    else
        text = "Reason: " + reason +
               "\n\nIf you think this is a mistake, update or reinstall BattlEye: close the game, open the Conan "
               "Exiles install folder, go to ConanSandbox\\Binaries\\Win64\\BattlEye, run Uninstall_BattlEye.bat and "
               "then Install_BattlEye.bat";
    return text + "\n\nYou will be disconnected in a few seconds.";
}
// Game thread. Only kicks made by the BattlEye callback are held; every other kick goes straight through.
bool KickPlayerHook(void *session, void *controller, const void *reason) {
    if (!inBattlEyeKick || battlEyeKickNoticeOff || !enabled || GetCurrentThreadId() != gameThreadId)
        return originalKickPlayer(session, controller, reason);
    try {
        auto held = HeldKick{Ref(reinterpret_cast<uintptr_t>(session)), Ref(reinterpret_cast<uintptr_t>(controller)),
                             battlEyeKickReason, GetTickCount64()};
        SendMessageBox(reinterpret_cast<uintptr_t>(controller), "Disconnected by BattlEye",
                       BattlEyeKickNotice(battlEyeKickReason));
        if (heldKicks.size() >= 64)
            Fail("too_many_held_kicks");
        heldKicks.push_back(std::move(held));
        ++battlEyeKickNotices;
        return true;
    } catch (const std::exception &e) {
        LogRuntime(std::string("BattlEye kick notice failed, kicking now: ") + e.what());
        return originalKickPlayer(session, controller, reason);
    }
}
// Game thread, every tick, also while the runtime is disabled so a held kick is never lost.
void BattlEyeKickTick() {
    auto now = GetTickCount64();
    while (!heldKicks.empty() && (now - heldKicks.front().at >= battlEyeKickDelayMs || !enabled)) {
        auto kick = std::move(heldKicks.front());
        heldKicks.pop_front();
        try {
            auto session = Resolve(kick.session);
            auto controller = Resolve(kick.controller);
            OwnedText reason("BattlEye: " + kick.reason);
            originalKickPlayer(reinterpret_cast<void *>(session), reinterpret_cast<void *>(controller),
                               reason.bytes.data());
            ++battlEyeHeldKicksDone;
            LogRuntime("Held BattlEye kick done (" + kick.reason + ")");
        } catch (const std::exception &e) {
            ++battlEyeHeldKicksDropped;
            LogRuntime("Held BattlEye kick dropped, player already gone (" + kick.reason + "): " + e.what());
        }
    }
}

// Account rescue (build 27294868). Funcom moved accounts from the old "A-..." ids to a new master UID. The join
// path inserts an account for the new UID when it finds none; the identity path (after VerifyIdentity) looks up the
// old account by Steam id (P) and the new UID (M) and decides: no P or P == M, nothing to do; M == 0, swap P to the
// new UID; otherwise delete P with every character on it as a "broken account". When the player joins before
// VerifyIdentity returns, M is the empty row the join path just made, so a player's whole account was deleted
// (Billy, 10 Dec). The decision function is hooked: when the delete branch would run and M is that empty row, M is
// deleted here (guarded, synchronously, on our own SQLite connection) and the original then runs as the swap, so
// the game's own SQL renames P and its login continuation gets P. Anything unexpected keeps both accounts: the
// original runs as "no old account", and the player is left on M without anything being deleted.
// Build 27317456 no longer deletes (cvar dw.Account.DeleteBrokenAccounts, default off) but its lookup now returns M
// for both ids, so the same race strands the player on the empty M; the hook brings the old account back the same
// way (RemoveStrandedNewAccount). The join path that creates M is unchanged, so the race itself is still there.
// The decision function: (ctx, ids). ids = {int64 P; int64 M}. ctx: +0x08 FString platform id, +0x18 FString UID.
using AccountDecideFn = void (*)(void *, int64_t *);
AccountDecideFn originalAccountDecide{};
uintptr_t accountDecideCode{};
std::atomic<bool> accountRescueOff{false};
std::atomic<uint64_t> accountRescues{0}, accountRescuesSuppressed{0}, accountRescueKicks{0},
    accountRescueKicksDropped{0};
std::filesystem::path accountDatabase;
std::mutex accountRescueMutex;
std::deque<Json> accountRescueSamples;
struct RescueKick {
    std::string uid;
    uint64_t firstAt{}, at{};
    bool noticed{};
};
std::deque<RescueKick> rescueKicks; // accountRescueMutex
std::atomic<bool> rescueKicksPending{false};
constexpr uint64_t rescueKickDelayMs = 2000, rescueKickNoticeMs = 4000, rescueKickGiveUpMs = 60000;

// Windows' own SQLite (System32\winsqlite3.dll), so no SQLite source has to be built in.
struct WinSqlite {
    HMODULE module{};
    int (*open)(const char *, void **, int, const char *){};
    int (*close)(void *){};
    int (*busyTimeout)(void *, int){};
    int (*exec)(void *, const char *, void *, void *, char **){};
    int (*prepare)(void *, const char *, int, void **, const char **){};
    int (*bindInt64)(void *, int, int64_t){};
    int (*bindText)(void *, int, const char *, int, void *){};
    int (*step)(void *){};
    int64_t (*columnInt64)(void *, int){};
    const unsigned char *(*columnText)(void *, int){};
    int (*columnCount)(void *){};
    int (*finalize)(void *){};
    int (*changes)(void *){};
    const char *(*errmsg)(void *){};
} sqlite;
bool LoadWinSqlite() {
    if (sqlite.module)
        return true;
    auto module = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return false;
    auto get = [&](auto &slot, const char *name) {
        slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(GetProcAddress(module, name));
        return slot != nullptr;
    };
    if (!get(sqlite.open, "sqlite3_open_v2") || !get(sqlite.close, "sqlite3_close") ||
        !get(sqlite.busyTimeout, "sqlite3_busy_timeout") || !get(sqlite.exec, "sqlite3_exec") ||
        !get(sqlite.prepare, "sqlite3_prepare_v2") || !get(sqlite.bindInt64, "sqlite3_bind_int64") ||
        !get(sqlite.bindText, "sqlite3_bind_text") || !get(sqlite.step, "sqlite3_step") ||
        !get(sqlite.columnInt64, "sqlite3_column_int64") || !get(sqlite.finalize, "sqlite3_finalize") ||
        !get(sqlite.columnText, "sqlite3_column_text") || !get(sqlite.columnCount, "sqlite3_column_count") ||
        !get(sqlite.changes, "sqlite3_changes") || !get(sqlite.errmsg, "sqlite3_errmsg"))
        return false;
    sqlite.module = module;
    return true;
}
class SqliteDb {
  public:
    static constexpr int readOnly = 0x1, readWrite = 0x2, create = 0x2 | 0x4;
    explicit SqliteDb(const std::filesystem::path &path, int mode = readWrite) {
        if (!LoadWinSqlite())
            Fail("winsqlite3_unavailable");
        auto utf8 = path.u8string();
        constexpr int noMutex = 0x8000;
        if (sqlite.open(reinterpret_cast<const char *>(utf8.c_str()), &db, mode | noMutex, nullptr) != 0) {
            std::string message = db ? sqlite.errmsg(db) : "no handle";
            if (db)
                sqlite.close(db);
            Fail("database_open_failed:" + message);
        }
        sqlite.busyTimeout(db, 2000);
    }
    ~SqliteDb() {
        if (inTransaction)
            sqlite.exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        if (db)
            sqlite.close(db);
    }
    SqliteDb(const SqliteDb &) = delete;
    SqliteDb &operator=(const SqliteDb &) = delete;
    void Exec(const char *sql) {
        if (sqlite.exec(db, sql, nullptr, nullptr, nullptr) != 0)
            Fail(std::string("sql_failed:") + sqlite.errmsg(db));
    }
    void Begin() {
        Exec("BEGIN IMMEDIATE");
        inTransaction = true;
    }
    void Commit() {
        Exec("COMMIT");
        inTransaction = false;
    }
    // Runs one statement; binds are int64 or text in order. Returns column 0 of the first row (0 with no row) and,
    // through changed, how many rows it changed.
    int64_t Run(const char *sql, const std::vector<std::variant<int64_t, std::string>> &binds, int *changed = nullptr) {
        auto owned = Prepare(sql, binds);
        auto statement = owned.get();
        int64_t value = 0;
        int status = sqlite.step(statement);
        if (status == 100) // SQLITE_ROW
            value = sqlite.columnInt64(statement, 0);
        else if (status != 101) // SQLITE_DONE
            Fail(std::string("sql_step_failed:") + sqlite.errmsg(db));
        if (changed)
            *changed = sqlite.changes(db);
        return value;
    }

    // Every row of a query, as text (NULL is empty).
    std::vector<std::vector<std::string>> Rows(const char *sql,
                                               const std::vector<std::variant<int64_t, std::string>> &binds) {
        auto owned = Prepare(sql, binds);
        std::vector<std::vector<std::string>> rows;
        int status;
        while ((status = sqlite.step(owned.get())) == 100) { // SQLITE_ROW
            std::vector<std::string> row(static_cast<size_t>(sqlite.columnCount(owned.get())));
            for (size_t i = 0; i < row.size(); ++i)
                if (auto text = sqlite.columnText(owned.get(), static_cast<int>(i)))
                    row[i] = reinterpret_cast<const char *>(text);
            rows.push_back(row);
        }
        if (status != 101) // SQLITE_DONE
            Fail(std::string("sql_step_failed:") + sqlite.errmsg(db));
        return rows;
    }

  private:
    using Statement = std::unique_ptr<void, int (*)(void *)>;
    Statement Prepare(const char *sql, const std::vector<std::variant<int64_t, std::string>> &binds) {
        void *statement{};
        if (sqlite.prepare(db, sql, -1, &statement, nullptr) != 0 || !statement)
            Fail(std::string("sql_prepare_failed:") + sqlite.errmsg(db));
        std::unique_ptr<void, int (*)(void *)> owned(statement, sqlite.finalize);
        for (int i = 0; i < static_cast<int>(binds.size()); ++i) {
            int status = std::holds_alternative<int64_t>(binds[i])
                             ? sqlite.bindInt64(statement, i + 1, std::get<int64_t>(binds[i]))
                             : sqlite.bindText(statement, i + 1, std::get<std::string>(binds[i]).c_str(), -1,
                                               reinterpret_cast<void *>(-1)); // SQLITE_TRANSIENT
            if (status != 0)
                Fail(std::string("sql_bind_failed:") + sqlite.errmsg(db));
        }
        return owned;
    }
    void *db{};
    bool inTransaction{};
};

// Deletes account M only if it is exactly the empty row the join path made: it holds the new UID and has no
// characters, while P exists with a different user. Returns P's character count. Throws on anything else.
int RemoveEmptyNewAccount(int64_t p, int64_t m, const std::string &uid) {
    if (accountDatabase.empty())
        Fail("database_path_unknown");
    SqliteDb db(accountDatabase);
    db.Begin();
    if (db.Run("SELECT count(*) FROM account WHERE id = ?1 AND user = ?2", {m, uid}) != 1)
        Fail("new_account_not_found_with_uid");
    if (db.Run("SELECT count(*) FROM account WHERE id = ?1 AND user IS NOT ?2", {p, uid}) != 1)
        Fail("old_account_not_found");
    // characters.playerId is TEXT.
    auto mCharacters = db.Run("SELECT count(*) FROM characters WHERE playerId = ?1", {std::to_string(m)});
    if (mCharacters != 0)
        Fail("new_account_has_characters:" + std::to_string(mCharacters));
    auto pCharacters = db.Run("SELECT count(*) FROM characters WHERE playerId = ?1", {std::to_string(p)});
    int changed = 0;
    db.Run("DELETE FROM account WHERE id = ?1 AND user = ?2 AND NOT EXISTS "
           "(SELECT 1 FROM characters WHERE playerId = ?3)",
           {m, uid, std::to_string(m)}, &changed);
    if (changed != 1)
        Fail("new_account_delete_changed:" + std::to_string(changed));
    db.Commit();
    return static_cast<int>(pCharacters);
}
// Build 27317456 changed the lookup to max(id) over every row matching the platform id, so in the race the empty M
// row is found as both the platform account and the master account (P == M) and the old account is never looked at:
// the player lands on character creation with their characters hidden on the old row. This finds that old row: the
// player's account M holds the UID and has no characters, and exactly one other row for the same platform id, with
// an old-style user ("A-..." or the platform id itself) and at least one character, exists. M is then removed as in
// RemoveEmptyNewAccount and the old row's id returned. 0 when the login is not a stranded one (the usual case: one
// read, no write). Throws when it looks stranded but something does not add up.
int64_t RemoveStrandedNewAccount(int64_t m, const std::string &uid, const std::string &platformId,
                                 int &oldCharacters) {
    if (accountDatabase.empty() || platformId.empty())
        return 0;
    SqliteDb db(accountDatabase);
    // Cheap read first: a player with characters on M, or with no other row, is not stranded.
    if (db.Run("SELECT count(*) FROM characters WHERE playerId = ?1", {std::to_string(m)}) != 0)
        return 0;
    constexpr const char *oldRows = "FROM account WHERE platformId = ?1 AND id <> ?2 AND user IS NOT ?3 AND "
                                    "(user LIKE 'A-%' OR user = ?1 OR user = 'PF' || ?1)";
    if (db.Run((std::string("SELECT count(*) ") + oldRows).c_str(), {platformId, m, uid}) == 0)
        return 0;
    db.Begin();
    if (db.Run((std::string("SELECT count(*) ") + oldRows).c_str(), {platformId, m, uid}) != 1)
        Fail("several_old_accounts");
    auto old = db.Run((std::string("SELECT id ") + oldRows).c_str(), {platformId, m, uid});
    oldCharacters = static_cast<int>(db.Run("SELECT count(*) FROM characters WHERE playerId = ?1", {std::to_string(old)}));
    if (oldCharacters == 0)
        return 0; // nothing to bring back; the destructor rolls back
    if (old > m)
        Fail("old_account_newer");
    if (db.Run("SELECT count(*) FROM account WHERE id = ?1 AND user = ?2", {m, uid}) != 1)
        Fail("new_account_not_found_with_uid");
    int changed = 0;
    db.Run("DELETE FROM account WHERE id = ?1 AND user = ?2 AND NOT EXISTS "
           "(SELECT 1 FROM characters WHERE playerId = ?3)",
           {m, uid, std::to_string(m)}, &changed);
    if (changed != 1)
        Fail("new_account_delete_changed:" + std::to_string(changed));
    db.Commit();
    return old;
}
void RecordAccountRescue(Json sample) {
    sample["atUtcMs"] = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    std::lock_guard<std::mutex> lock(accountRescueMutex);
    accountRescueSamples.push_back(std::move(sample));
    if (accountRescueSamples.size() > 32)
        accountRescueSamples.pop_front();
}
void AccountDecideHook(void *ctx, int64_t *ids) {
    if (!enabled || accountRescueOff || !ctx || !ids || ids[0] == 0 || ids[1] == 0)
        return originalAccountDecide(ctx, ids); // nothing to do, or the swap: untouched
    const bool stranded = ids[0] == ids[1]; // 27317456: the race shows up as P == M (see RemoveStrandedNewAccount)
    int64_t p = ids[0];
    const int64_t m = ids[1];
    std::string uid, platformId, problem;
    int pCharacters = -1;
    try {
        uid = ReadFString(reinterpret_cast<uintptr_t>(ctx) + 0x18);
        platformId = ReadFString(reinterpret_cast<uintptr_t>(ctx) + 0x08);
        if (uid.empty())
            Fail("no_uid");
        if (stranded) {
            p = RemoveStrandedNewAccount(m, uid, platformId, pCharacters);
            if (!p)
                return originalAccountDecide(ctx, ids); // an ordinary login of a converted account
        } else
            pCharacters = RemoveEmptyNewAccount(p, m, uid);
    } catch (const std::exception &e) {
        problem = e.what();
    } catch (...) {
        problem = "unknown_error";
    }
    auto thread = GetCurrentThreadId();
    std::string where = thread == gameThreadId ? "game thread" : "thread " + std::to_string(thread);
    if (stranded && !problem.empty()) {
        // Nothing was changed; the game carries on as it would have (the player stays on M).
        originalAccountDecide(ctx, ids);
        ++accountRescuesSuppressed;
        LogRuntime("Account rescue: stranded login NOT rescued M=" + std::to_string(m) + " uid " + uid +
                   ", platform " + platformId + ": " + problem + " (" + where + "); left for an admin");
        RecordAccountRescue({{"outcome", "stranded-suppressed"}, {"new", m}, {"problem", problem}, {"uid", uid},
                             {"platformId", platformId}, {"gameThread", thread == gameThreadId}});
        return;
    }
    if (problem.empty()) {
        int64_t swap[2] = {p, 0};
        originalAccountDecide(ctx, swap); // the game's swap: UPDATE account SET user = <uid> WHERE id = P
        ++accountRescues;
        LogRuntime("Account rescue: kept dbId " + std::to_string(p) + " (" + std::to_string(pCharacters) +
                   " characters), removed empty dbId " + std::to_string(m) + ", uid " + uid + ", platform " +
                   platformId + " (" + where + ")");
        RecordAccountRescue({{"outcome", stranded ? "rescued-stranded" : "rescued"}, {"kept", p}, {"removed", m},
                             {"characters", pCharacters},
                             {"uid", uid}, {"platformId", platformId}, {"gameThread", thread == gameThreadId}});
        std::lock_guard<std::mutex> lock(accountRescueMutex);
        auto now = GetTickCount64();
        rescueKicks.push_back({uid, now, now + rescueKickDelayMs, false});
        rescueKicksPending = true;
        return;
    }
    // Never let the game delete P: run it as "no old account", so the player is left on M and nothing is deleted.
    int64_t keep[2] = {0, m};
    originalAccountDecide(ctx, keep);
    ++accountRescuesSuppressed;
    LogRuntime("Account rescue: delete SUPPRESSED P=" + std::to_string(p) + " M=" + std::to_string(m) + " uid " +
               uid + ", platform " + platformId + ": " + problem + " (" + where + "); both accounts left for an admin");
    RecordAccountRescue({{"outcome", "suppressed"}, {"old", p}, {"new", m}, {"problem", problem}, {"uid", uid},
                         {"platformId", platformId}, {"gameThread", thread == gameThreadId}});
}
// Game thread. The player's session was set up on the removed account M before the rescue, so they are told why
// and then kicked; on rejoin the join path finds P by the UID and loads the old character.
void AccountRescueTick() {
    auto now = GetTickCount64();
    std::lock_guard<std::mutex> lock(accountRescueMutex);
    for (auto it = rescueKicks.begin(); it != rescueKicks.end();) {
        if (now < it->at) {
            ++it;
            continue;
        }
        bool done = false;
        try {
            uintptr_t controller = 0;
            for (auto state : PlayerStates())
                try {
                    if (StringMember(state, "MasterAccountId") == it->uid) {
                        controller = Return<uintptr_t>(Invoke(state, "GetPlayerController", {}, "ObjectProperty", 8));
                        break;
                    }
                } catch (...) {
                }
            if (!controller) {
                if (now - it->firstAt > rescueKickGiveUpMs) {
                    ++accountRescueKicksDropped;
                    LogRuntime("Account rescue kick dropped: no player with uid " + it->uid + " after " +
                               std::to_string(rescueKickGiveUpMs / 1000) + " s");
                    done = true;
                } else
                    it->at = now + 1000;
            } else if (!it->noticed) {
                it->noticed = true;
                it->at = now + rescueKickNoticeMs;
                SendMessageBox(controller, "Account updated",
                               "Your account was moved to the new server version and your characters are safe.\n\n"
                               "You will be disconnected in a few seconds. Please rejoin to load your character.");
            } else {
                uintptr_t gameSession = 0;
                ValidatedBattlEyeInstance(&gameSession);
                if (!sessionKickSlot)
                    Fail("kick_slot_unknown");
                auto kick = reinterpret_cast<KickPlayerFn>(Get<uintptr_t>(Get<uintptr_t>(gameSession) + sessionKickSlot));
                if (!InExecutableSection(reinterpret_cast<uintptr_t>(kick), true))
                    Fail("kick_outside_code");
                OwnedText reason("Your account was updated for the new server version. Please rejoin.");
                kick(reinterpret_cast<void *>(gameSession), reinterpret_cast<void *>(controller), reason.bytes.data());
                ++accountRescueKicks;
                LogRuntime("Account rescue kick done: uid " + it->uid);
                done = true;
            }
        } catch (const std::exception &e) {
            if (now - it->firstAt > rescueKickGiveUpMs) {
                ++accountRescueKicksDropped;
                LogRuntime("Account rescue kick dropped: uid " + it->uid + ": " + e.what());
                done = true;
            } else
                it->at = now + 1000;
        }
        it = done ? rescueKicks.erase(it) : std::next(it);
    }
    rescueKicksPending = !rescueKicks.empty();
}
// Every function whose static log record points at this UTF-16 text, as unwind entry starts.
std::set<uintptr_t> FunctionsLoggingWide(const std::wstring &text) {
    std::vector<unsigned char> pattern(reinterpret_cast<const unsigned char *>(text.c_str()),
                                       reinterpret_cast<const unsigned char *>(text.c_str()) +
                                           (text.size() + 1) * sizeof(wchar_t));
    std::set<uintptr_t> functions;
    for (auto string : FindInSections(pattern, false)) {
        std::vector<unsigned char> pointer(8);
        memcpy(pointer.data(), &string, 8);
        for (auto record : FindInSections(pointer, false))
            for (auto lea : LeaRcxTo(record)) {
                DWORD64 base{};
                if (auto entry = RtlLookupFunctionEntry(lea, &base, nullptr); entry && base == engine.imageBase)
                    functions.insert(base + entry->BeginAddress);
            }
    }
    return functions;
}
// The decision function is found from both of its log lines, then every part of it the hook relies on is checked.
void ArmAccountRescue() {
    auto deleting = FunctionsLoggingWide(L"Deleting broken account: %s dbId: %d");
    auto swapping = FunctionsLoggingWide(L"Account swap from %s to %s dbId: %d");
    if (deleting.size() != 1 || swapping.size() != 1)
        Fail("decision_function_matches:" + std::to_string(deleting.size()) + "/" + std::to_string(swapping.size()));
    if (*deleting.begin() != *swapping.begin())
        Fail("log_lines_in_different_functions");
    auto function = *deleting.begin();
    auto code = FunctionCode(function);
    auto count = [&](std::initializer_list<int> pattern) {
        int found = 0;
        for (size_t i = 0; i + pattern.size() <= code.size(); ++i) {
            size_t j = 0;
            for (auto b : pattern) {
                if (b >= 0 && code[i + j] != b)
                    break;
                ++j;
            }
            found += j == pattern.size();
        }
        return found;
    };
    // mov [rsp+18h],rbx; push rbp/rsi/rdi/r12-r15; lea rbp,[rsp-140h]; sub rsp,240h
    if (!CodeMatches(function, {0x48, 0x89, 0x5c, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
                                0x41, 0x57, 0x48, 0x8d, 0xac, 0x24, -1, -1, -1, -1, 0x48, 0x81, 0xec}))
        Fail("prologue_mismatch");
    // 27294868: mov rax,[rdx] (P); lea r13,[rdx+8] (&M); test rax,rax; jz out; cmp rax,[r13]; jz out
    // 27317456: mov rcx,[rdx] (P); test rcx,rcx; jz out; mov rax,[rdx+8] (M); cmp rcx,rax; jz out
    if (count({0x48, 0x8b, 0x02, 0x4c, 0x8d, 0x6a, 0x08, 0x48, 0x85, 0xc0, 0x0f, 0x84, -1, -1, -1, -1, 0x49, 0x3b,
               0x45, 0x00, 0x0f, 0x84}) +
            count({0x48, 0x8b, 0x0a, 0x48, 0x85, 0xc9, 0x0f, 0x84, -1, -1, -1, -1, 0x48, 0x8b, 0x42, 0x08, 0x48, 0x3b,
                   0xc8, 0x0f, 0x84}) !=
        1)
        Fail("entry_checks_mismatch");
    // 27294868: cmp qword [r13],0; jz swap. 27317456: cmp qword [r12+8],0; jz swap
    if (count({0x49, 0x83, 0x7d, 0x00, 0x00, 0x0f, 0x84}) + count({0x49, 0x83, 0x7c, 0x24, 0x08, 0x00, 0x0f, 0x84}) !=
        1)
        Fail("swap_branch_check_mismatch");
    // The log lines read the UID (FString num at ctx+0x20) and the platform id (num at ctx+0x10) through r14 = ctx.
    if (count({0x41, 0x83, 0x7e, 0x20, 0x00}) < 1 || count({0x41, 0x83, 0x7e, 0x10, 0x00}) < 1)
        Fail("context_string_reads_mismatch");
    if (!sessionKickSlot)
        LogRuntime("Account rescue: KickPlayer slot unknown, a rescued player has to rejoin by themselves");
    accountDatabase = logDirectory.parent_path().parent_path() / L"Saved" / L"game_0.db";
    if (GetFileAttributesW(accountDatabase.c_str()) == INVALID_FILE_ATTRIBUTES)
        Fail("database_not_found:" + accountDatabase.string());
    if (!LoadWinSqlite())
        Fail("winsqlite3_unavailable");
    accountDecideCode = function;
}

// Ophidian Magi's Cache limit. Mek-Kamoses sells a cache for 15 Bloodcrystal through his dialogue, and that
// purchase skips the backpack's slot limit, so players stack thousands until the inventory breaks. Once a
// backpack holds magiCacheLimit caches, his ServerPurchaseFromNPC RPC is dropped before it runs (nothing is paid
// or given) and the player is told to open them with !opencaches. Any failure lets the purchase through.
// ConanCore.magi-limit-off beside the DLLs turns it off; ConanCore.magi-limit holding a number changes the limit.
constexpr const char *magiShopEntry = "BountyMerchantMek1"; // NpcDialogues row whose offer is one cache
constexpr int magiCacheTemplate = 11180, magiCacheDefaultLimit = 1000;
std::atomic<int> magiCacheLimit{magiCacheDefaultLimit};
constexpr uint32_t netServerFunction = 0x00200000; // FUNC_NetServer
uintptr_t magiPurchaseFunction{};
std::unordered_set<uintptr_t> otherServerRpcs; // game thread only
std::atomic<bool> magiLimitOff{false};
std::atomic<uint64_t> magiPurchasesSeen{0}, magiPurchasesBlocked{0}, magiLimitErrors{0};
std::string MagiLimitMessage(int held, int limit);

// Called for every ProcessEvent: anything that is not a client-to-server RPC leaves after one flag test.
bool IsMagiPurchase(uintptr_t function) {
    if (!(*reinterpret_cast<const uint32_t *>(function + 0xb0) & netServerFunction))
        return false;
    if (function == magiPurchaseFunction)
        return true;
    if (otherServerRpcs.count(function))
        return false;
    if (ObjectName(function) != "ServerPurchaseFromNPC" ||
        ObjectName(Get<uintptr_t>(function + 0x20)) != "DialogueComponent_C") {
        otherServerRpcs.insert(function);
        return false;
    }
    // The NPC's dialogue component is the first parameter; anything else means the blueprint changed.
    auto fn = FindFunction(Get<uintptr_t>(function + 0x20), "ServerPurchaseFromNPC");
    if (fn.address != function || fn.parameters.empty() || fn.parameters[0].name != "FromNpcDialogueComponent" ||
        fn.parameters[0].type != "ObjectProperty" || fn.parameters[0].offset != 0) {
        otherServerRpcs.insert(function);
        LogRuntime("Magi cache limit disabled: ServerPurchaseFromNPC layout changed");
        return false;
    }
    magiPurchaseFunction = function;
    LogRuntime("Magi cache limit armed: ServerPurchaseFromNPC resolved");
    return true;
}
// True when the purchase must not run. `component` is the buyer's dialogue component.
bool BlockMagiPurchase(uintptr_t component, uintptr_t parameters) {
    auto npc = Get<uintptr_t>(parameters);
    if (!npc)
        return false;
    Ref(npc, true);
    auto entry = Member(npc, "DialogueTableEntry");
    if (entry.type != "NameProperty" || entry.size != 8)
        Fail("dialogue_entry_schema_mismatch");
    if (Name(engine.names, Get<uint32_t>(npc + entry.offset)) != magiShopEntry || Get<uint32_t>(npc + entry.offset + 4))
        return false;
    ++magiPurchasesSeen;
    auto pawn = Return<uintptr_t>(Invoke(component, "GetOwner", {}, "ObjectProperty", 8));
    if (!pawn || !ClassIs(Get<uintptr_t>(pawn + 0x10), Class("ConanCharacter")))
        return false;
    auto held = TemplateCount(CharacterInventory(pawn, "backpack"), magiCacheTemplate);
    auto limit = magiCacheLimit.load();
    if (held < limit)
        return false;
    ++magiPurchasesBlocked;
    if (auto controller = PointerMember(pawn, "Controller"))
        SendChat(controller, "Global", "Server", MagiLimitMessage(held, limit));
    return true;
}

// Siege support rule. A placeable resting on a trebuchet, ballista or siege foundation is held up by that siege
// engine, not by the base around it (production, November 2026: vaults stacked on trebuchets inside a base). The
// siege engine is its own building, so the usual raid of the floor under a vault does nothing. Placing any
// placeable other than a siege part on or inside a siege engine's collision bounds is refused before the
// BP_BuildSystem_v2 ServerPlacePlaceable RPC runs (nothing is spent) and the player is told why. Siege engines are
// found by a worker scan every 30 s, and again right after a siege part is placed. Any failure lets the placement
// through. ConanCore.siege-support-off beside the DLLs turns it off.
constexpr const char *siegeClassNames[] = {"BP_V2_Trebuchet_Foundation_C", "BP_V2_Trebuchet_Base_C",
                                           "BP_Ballista_Complete_C"};
// Siege Weapon Base, Trebuchet Frame, Trebuchet, Ballista: the parts that belong on a siege foundation.
const std::set<int> siegePartTemplates = {89801, 89811, 89812, 89813, 89814};
// Explosive Jar and timed Explosive Jar: placed through the same RPC, and they must stick to a siege engine so raiders
// can blow it up (production, 28 Nov 2026: the rule stopped jars going on trebuchets).
const std::set<int> siegeExplosiveTemplates = {80901, 80902};
constexpr double siegeSupportMargin = 60;     // the placeable's own footprint, beyond the bounds' edge
constexpr double siegeSupportBelow = 50;      // below the bounds' bottom
constexpr double siegeSupportAbove = 120;     // above the bounds' top: resting on it
uintptr_t siegePlaceFunction{};
int siegeTransformOffset = -1, siegeTranslationOffset = -1, siegeRecipeOffset = -1;
std::unordered_set<uintptr_t> siegeOtherRpcs; // game thread only
std::atomic<bool> siegeSupportOff{false}, siegeRescanRequested{true};
std::atomic<bool> ramFixOff{false}; // BatteringRam.inl
std::atomic<uint64_t> ramsFixed{0}, ramFixErrors{0};
std::string SiegeSupportMessage();
std::atomic<uint64_t> siegePlacementsChecked{0}, siegePlacementsBlocked{0}, siegeSupportErrors{0}, siegeScans{0},
    siegeScanMs{0}, siegeEnginesKnown{0};
std::mutex siegeMutex;
std::vector<Handle> siegeEngines; // guarded by siegeMutex
std::deque<Json> siegeBlockSamples; // guarded by siegeMutex

// Worker thread: every live (non-default) object whose class descends from a siege engine class.
void RefreshSiegeEngines() {
    auto began = GetTickCount64();
    std::map<uintptr_t, bool> matches;
    std::vector<Handle> found;
    Snapshot([&](uintptr_t, uintptr_t klass, uint32_t flags, Handle h) {
        if (flags & (0x10 | 0x20) || h.serial <= 0)
            return;
        auto known = matches.find(klass);
        bool match = false;
        if (known != matches.end())
            match = known->second;
        else {
            std::set<uintptr_t> seen;
            for (auto k = klass; k && !match && seen.size() < 64 && seen.insert(k).second; k = Get<uintptr_t>(k + 0x40)) {
                auto name = ObjectName(k);
                for (auto siege : siegeClassNames)
                    match = match || name == siege;
            }
            matches[klass] = match;
        }
        if (match && found.size() < 4096)
            found.push_back(h);
    });
    siegeEnginesKnown = found.size();
    {
        std::lock_guard<std::mutex> lock(siegeMutex);
        siegeEngines = std::move(found);
    }
    ++siegeScans;
    siegeScanMs = GetTickCount64() - began;
}
// Called for every ProcessEvent: anything that is not a client-to-server RPC leaves after one flag test.
bool IsPlacePlaceable(uintptr_t function) {
    if (!(*reinterpret_cast<const uint32_t *>(function + 0xb0) & netServerFunction))
        return false;
    if (function == siegePlaceFunction)
        return true;
    if (siegeOtherRpcs.count(function))
        return false;
    if (ObjectName(function) != "ServerPlacePlaceable" ||
        ObjectName(Get<uintptr_t>(function + 0x20)) != "BP_BuildSystem_v2_C") {
        siegeOtherRpcs.insert(function);
        return false;
    }
    auto fn = FindFunction(Get<uintptr_t>(function + 0x20), "ServerPlacePlaceable");
    int transform = -1, recipe = -1, translation = -1;
    uintptr_t transformStruct = 0;
    for (auto &p : fn.parameters) {
        if (p.name == "World Transform" && p.type == "StructProperty" && StructType(p) == "Transform" && p.size == 96) {
            transform = p.offset;
            transformStruct = Get<uintptr_t>(p.address + 0x70);
        }
        if (p.name == "RecipeTemplateID" && p.type == "IntProperty" && p.size == 4)
            recipe = p.offset;
    }
    if (transform >= 0)
        for (auto &member : Fields(transformStruct))
            if (member.name == "Translation" && member.type == "StructProperty" && member.size == 24)
                translation = member.offset;
    if (fn.address != function || transform < 0 || recipe < 0 || translation < 0 || translation + 24 > 96) {
        siegeOtherRpcs.insert(function);
        LogRuntime("Siege support rule disabled: ServerPlacePlaceable layout changed");
        return false;
    }
    siegeTransformOffset = transform;
    siegeRecipeOffset = recipe;
    siegeTranslationOffset = translation;
    siegePlaceFunction = function;
    LogRuntime("Siege support rule armed: ServerPlacePlaceable resolved");
    return true;
}
// AActor::GetActorBounds(bOnlyCollidingComponents, out Origin, out BoxExtent, bIncludeFromChildActors).
std::pair<Vector3, Vector3> CollidingBounds(uintptr_t actor) {
    auto fn = FindFunction(Get<uintptr_t>(actor + 0x10), "GetActorBounds");
    int colliding = -1, origin = -1, extent = -1, children = -1;
    for (auto &p : fn.parameters) {
        if (p.name == "bOnlyCollidingComponents" && p.type == "BoolProperty" && p.boolMask == 0xff)
            colliding = p.offset;
        else if (p.name == "bIncludeFromChildActors" && p.type == "BoolProperty" && p.boolMask == 0xff)
            children = p.offset;
        else if (p.name == "Origin" && p.type == "StructProperty" && p.size == 24)
            origin = p.offset;
        else if (p.name == "BoxExtent" && p.type == "StructProperty" && p.size == 24)
            extent = p.offset;
        else
            Fail("actor_bounds_schema_mismatch:" + p.name);
    }
    if (colliding < 0 || origin < 0 || extent < 0 || fn.size > 256)
        Fail("actor_bounds_schema_mismatch");
    alignas(16) std::array<unsigned char, 256> frame{};
    frame[colliding] = 1;
    if (children >= 0)
        frame[children] = 0;
    originalEvent(reinterpret_cast<void *>(actor), reinterpret_cast<void *>(fn.address), frame.data());
    std::pair<Vector3, Vector3> result;
    memcpy(&result.first, frame.data() + origin, 24);
    memcpy(&result.second, frame.data() + extent, 24);
    return result;
}
// True when the placement must not run. `component` is the placer's BP_BuildSystem_v2 component.
bool BlockSiegeSupport(uintptr_t component, uintptr_t parameters) {
    auto recipe = Get<int>(parameters + siegeRecipeOffset);
    if (siegePartTemplates.count(recipe)) {
        siegeRescanRequested = true; // a new siege engine: find it before anything is stacked on it
        return false;
    }
    if (siegeExplosiveTemplates.count(recipe))
        return false;
    Vector3 at{};
    memcpy(&at, reinterpret_cast<const void *>(parameters + siegeTransformOffset + siegeTranslationOffset), 24);
    if (!std::isfinite(at.x) || !std::isfinite(at.y) || !std::isfinite(at.z))
        return false;
    ++siegePlacementsChecked;
    std::vector<Handle> engines;
    {
        std::unique_lock<std::mutex> lock(siegeMutex, std::try_to_lock);
        if (!lock.owns_lock())
            return false;
        engines = siegeEngines;
    }
    for (auto h : engines) {
        uintptr_t engine{};
        try {
            engine = Resolve(h);
        } catch (...) {
            continue;
        }
        auto [origin, extent] = CollidingBounds(engine);
        if (!std::isfinite(origin.x) || extent.x <= 0 || extent.y <= 0 || extent.z <= 0 || extent.x > 5000 ||
            extent.y > 5000 || extent.z > 5000)
            continue;
        if (std::abs(at.x - origin.x) > extent.x + siegeSupportMargin ||
            std::abs(at.y - origin.y) > extent.y + siegeSupportMargin ||
            at.z < origin.z - extent.z - siegeSupportBelow || at.z > origin.z + extent.z + siegeSupportAbove)
            continue;
        ++siegePlacementsBlocked;
        auto pawn = Return<uintptr_t>(Invoke(component, "GetOwner", {}, "ObjectProperty", 8));
        uintptr_t controller = 0;
        std::string player;
        if (pawn && ClassIs(Get<uintptr_t>(pawn + 0x10), Class("ConanCharacter"))) {
            controller = PointerMember(pawn, "Controller");
            if (auto state = PointerMember(pawn, "PlayerState"))
                try {
                    player = StringMember(state, "PlayerNamePrivate");
                } catch (...) {
                }
        }
        Json sample = {{"time", static_cast<uint64_t>(std::time(nullptr))}, {"player", player}, {"recipe", recipe},
                       {"location", VectorJson(at)}, {"siegeClass", ObjectName(Get<uintptr_t>(engine + 0x10))},
                       {"siegeLocation", VectorJson(origin)}};
        {
            std::lock_guard<std::mutex> lock(siegeMutex);
            siegeBlockSamples.push_back(sample);
            while (siegeBlockSamples.size() > 20)
                siegeBlockSamples.pop_front();
        }
        LogRuntime("Siege support rule refused a placement: " + sample.dump());
        if (controller)
            SendChat(controller, "Global", "Server", SiegeSupportMessage());
        return true;
    }
    return false;
}
struct RawName {
    uint32_t index{}, number{};
};
// A member of a reflected struct, including inherited members, with its expected type and size.
// The element struct and stride of a reflected TArray of structs.
// World events: the Votaries of Skelos sorcerer events (Grave Matters, Witch Hunt, ...) that
// BP_EventManager starts from its EventData table. Siptah is a tile of the one ConanSandbox world, so
// three things in Funcom's data keep every Siptah event from running (level names compare without case):
//  - SetAvailableEvents keeps only rows whose EventMap equals the region of the manager itself
//    (ExiledLands), which drops every Siptah row;
//  - the Siptah rows still name the Exiled Lands event levels (Event_GraveMatter_01) instead of the
//    Siptah ones the world streams (Siptah_Event_GraveMatter_01);
//  - the Siptah snake rows use the tag SnakeCult, which has no EventTagData row.
// This fixes the rows in memory, server side only:
//  - a Siptah row of a sorcerer tag whose every level has a Siptah_ streaming level gets those level
//    names and EventMap = ExiledLands. Rows without one (WitchHunt_02/03) stay as they are, so off;
//  - an Exiled Lands row naming a level the world does not stream (EL_WitchHunt_03) is left out too;
//  - its EventRegion becomes IsleOfSiptah when the name is also an Exiled Lands region ("NorthEast"),
//    so the region rule does not let a Siptah event block an Exiled Lands one;
//  - SnakeCult rows take the SnakeCultCaravan tag;
//  - an event actor finds its own row by level name and by EventMap == GetRegionOfActor(actor). For that
//    one caller, BP_Event_Base.GetEventNameFromLevelName, the Siptah region reads as ExiledLands;
//  - TagConcurrency of the sorcerer tags rises to ConanCore.world-events-per-type (default 2), and
//    ActiveEventsLimit, as StartEventByTag reads it, to at least ConanCore.world-events-limit (default 12);
//  - sorcerer event types Funcom has switched off are switched on (ConanCore.world-event-types lists them,
//    default all six; "none" switches none on). That goes through the manager's own
//    DebugSetActiveEventTag, which the shipping build gates on IsPackagedForDistribution: only that call
//    sees false.
// Every write is planned off the game thread from reflection, checked against the value it replaces and
// applied on the game thread. Anything unexpected leaves the game as Funcom ships it.
// ConanCore.world-events-off beside the DLLs, present at start, turns all of it off.
using NativeThunk = void (*)(void *, void *, void *);
struct NameWrite {
    uintptr_t address{};
    RawName from, to;
};
struct IntWrite {
    uintptr_t address{};
    int32_t from{}, to{};
};
struct WorldEventsPlan {
    Target manager, eventData, tagData;
    std::vector<NameWrite> names;
    std::vector<IntWrite> ints;
    RawName exiledLands, isleOfSiptah;
    Json siptahRows = Json::array(), skippedRows = Json::array(), tagLimits = Json::object();
};
const std::vector<std::string> sorcererTags = {"Blowback",  "GraveMatter",          "PortalsToYuggoth",
                                               "SacrificeInterrupted", "SnakeCultCaravan", "WitchHunt"};
constexpr int worldEventsDefaultLimit = 12, worldEventsDefaultPerType = 2;
std::mutex worldEventsMutex; // guards the fields below that the worker, game thread and status share
std::optional<WorldEventsPlan> worldEventsPlan;
std::string worldEventsState = "waiting", worldEventsProblem;
Json worldEventsApplied = Json::object();
std::atomic<bool> worldEventsOff{false}, worldEventsPlanned{false}, worldEventsDone{false};
std::atomic<int> worldEventsLimit{worldEventsDefaultLimit}, worldEventsPerType{worldEventsDefaultPerType};
std::atomic<int> worldEventsPlanFailures{0};
std::vector<std::string> worldEventsForcedTypes; // fixed once read at start
// Game thread only.
std::atomic<bool> worldEventsArmed{false};
RawName regionExiledLands, regionIsleOfSiptah;
uintptr_t regionFunction{}, tweakFunction{}, packagedFunction{};
NativeThunk originalRegionThunk{}, originalTweakThunk{}, originalPackagedThunk{};
uintptr_t startEventByTagFunction{};
uint32_t activeEventsLimitName{};
std::unordered_map<uint32_t, bool> regionCallerNames;
bool frameProbe{};
uintptr_t frameProbeNode{}, frameProbeObject{};
uint64_t worldEventsNextForceMs{};
std::atomic<uint64_t> regionRewrites{0}, limitRaises{0}, forcedTypeCalls{0}, worldEventsErrors{0};
Target worldEventsManager;

std::string NameString(RawName name) {
    auto text = Name(engine.names, name.index);
    if (!text.empty() && name.number)
        text += "_" + std::to_string(name.number - 1);
    return text;
}
bool StartsWith(const std::string &text, const char *prefix) {
    return text.rfind(prefix, 0) == 0;
}
// UDataTable: RowStruct at 0x28 is reflected and OnDataTableModified at 0x80, and the TMap<FName, uint8*>
// RowMap fills the 0x50 bytes between them. Only a map with no free slots is read, so every element is a row.
struct TableRow {
    std::string name;
    uintptr_t data{};
};
std::vector<TableRow> TableRows(uintptr_t table) {
    if (Member(table, "RowStruct").offset != 0x28 || Member(table, "OnDataTableModified").offset != 0x80)
        Fail("data_table_layout_not_approved");
    auto elements = Get<uintptr_t>(table + 0x30);
    auto count = Get<int>(table + 0x38), capacity = Get<int>(table + 0x3c), free = Get<int>(table + 0x64);
    if (!elements || count <= 0 || count > 4096 || capacity < count || free != 0)
        Fail("data_table_rows_not_supported");
    std::vector<unsigned char> bytes(static_cast<size_t>(count) * 24);
    if (!Read(elements, bytes.data(), bytes.size()))
        Fail("data_table_rows_unreadable");
    std::vector<TableRow> rows;
    std::set<std::string> seen;
    for (int i = 0; i < count; ++i) {
        RawName key;
        uintptr_t data{};
        memcpy(&key, bytes.data() + i * 24, 8);
        memcpy(&data, bytes.data() + i * 24 + 8, 8);
        auto name = NameString(key);
        if (name.empty() || !data || !seen.insert(name).second)
            Fail("data_table_row_invalid");
        rows.push_back({name, data});
    }
    return rows;
}
Property RowField(const std::vector<Property> &fields, const char *prefix, const char *type, int size) {
    std::optional<Property> found;
    for (auto &p : fields)
        if (StartsWith(p.name, prefix)) {
            if (found || p.type != type || p.size != size || p.arrayDim != 1)
                Fail(std::string("row_field_mismatch:") + prefix);
            found = p;
        }
    if (!found)
        Fail(std::string("row_field_missing:") + prefix);
    return *found;
}
RawName ReadName(uintptr_t address) {
    RawName name;
    if (!Read(address, &name, sizeof(name)))
        Fail("name_unreadable");
    return name;
}
// Runs on the worker thread: finds the manager and both tables, and plans every write.
void PlanWorldEvents() {
    auto dataTableClass = Class("DataTable");
    std::vector<Target> managers, eventData, tagData;
    std::map<uintptr_t, bool> isManagerClass;
    Snapshot([&](uintptr_t object, uintptr_t klass, uint32_t flags, Handle h) {
        if (flags & (0x10 | 0x20))
            return;
        if (klass == dataTableClass) {
            auto name = ObjectName(object);
            if (name != "EventData" && name != "EventTagData")
                return;
            auto package = ObjectName(Get<uintptr_t>(object + 0x20));
            if (package == "/Game/DLC/Special/Events/EventSystems/EventData")
                eventData.push_back({h.index, object, klass});
            else if (package == "/Game/DLC/Special/Events/EventSystems/EventTagData")
                tagData.push_back({h.index, object, klass});
            return;
        }
        auto known = isManagerClass.find(klass);
        if (known == isManagerClass.end())
            known = isManagerClass.emplace(klass, ObjectName(klass) == "BP_EventManager_C").first;
        if (known->second)
            managers.push_back({h.index, object, klass});
    });
    if (managers.empty() || eventData.empty() || tagData.empty())
        Fail("waiting_for_event_manager");
    if (managers.size() != 1 || eventData.size() != 1 || tagData.size() != 1)
        Fail("event_manager_or_tables_ambiguous");
    WorldEventsPlan plan;
    plan.manager = managers[0];
    plan.eventData = eventData[0];
    plan.tagData = tagData[0];
    // The Siptah event levels, by short name, from the world's streaming levels. WorldAsset is a
    // TSoftObjectPtr: a weak pointer, then FSoftObjectPath{PackageName, AssetName, SubPathString}.
    auto level = Get<uintptr_t>(plan.manager.object + 0x20);
    RequireClass(level, "Level");
    auto world = PointerMember(level, "OwningWorld");
    // Level names compare without case, as FNames do: Funcom's data says Event_Witchhunt_01 for the level
    // the world streams as Siptah_Event_WitchHunt_01.
    std::map<std::string, RawName> streamedLevels;
    for (auto streaming : ObjectArrayMember(world, "StreamingLevels", 50000)) {
        if (!streaming)
            continue;
        auto field = Member(streaming, "WorldAsset");
        if (field.type != "SoftObjectProperty" || field.size != 40)
            Fail("world_asset_layout_not_approved");
        auto package = NameString(ReadName(streaming + field.offset + 8));
        auto assetName = ReadName(streaming + field.offset + 16);
        auto short_ = NameString(assetName);
        if (short_.empty() || assetName.number || package.size() <= short_.size() ||
            package.compare(package.size() - short_.size() - 1, short_.size() + 1, "/" + short_) != 0)
            continue;
        streamedLevels[Lower(short_)] = assetName;
    }
    if (!streamedLevels.count("siptah_event_gravematter_01"))
        Fail("siptah_event_levels_not_found");
    auto rowStruct = Get<uintptr_t>(plan.eventData.object + 0x28);
    auto fields = Fields(rowStruct);
    auto tagField = RowField(fields, "EventTag_", "NameProperty", 8);
    auto mapField = RowField(fields, "EventMap_", "NameProperty", 8);
    auto regionField = RowField(fields, "EventRegion_", "NameProperty", 8);
    auto levelsField = RowField(fields, "LevelsForEvent_", "ArrayProperty", 16);
    auto levelsInner = ArrayInner(levelsField);
    if (!levelsInner || levelsInner->type != "NameProperty" || levelsInner->size != 8)
        Fail("row_field_mismatch:LevelsForEvent_");
    auto rows = TableRows(plan.eventData.object);
    std::optional<RawName> exiledLands, isle, caravan;
    std::set<std::string> exiledRegions;
    for (auto &row : rows) {
        auto map = ReadName(row.data + mapField.offset);
        if (StartsWith(row.name, "EL_")) {
            if (!exiledLands)
                exiledLands = map;
            exiledRegions.insert(NameString(ReadName(row.data + regionField.offset)));
        }
        if (StartsWith(row.name, "Siptah_") && NameString(map) == "IsleOfSiptah" && !isle)
            isle = map;
        if (row.name == "EL_SnakeCultCaravan_01")
            caravan = ReadName(row.data + tagField.offset);
    }
    if (!exiledLands || NameString(*exiledLands) != "ExiledLands" || !isle || !caravan ||
        NameString(*caravan) != "SnakeCultCaravan")
        Fail("event_data_names_not_found");
    plan.exiledLands = *exiledLands;
    plan.isleOfSiptah = *isle;
    const std::set<std::string> siptahTags = {"Blowback",  "GraveMatter", "PortalsToYuggoth", "SacrificeInterrupted",
                                              "SnakeCult", "WitchHunt"};
    // An Exiled Lands row whose level the world does not stream (EL_WitchHunt_03 names Event_WitchHunt_03,
    // which does not exist) starts nothing and fails every time it is picked: it takes EventMap =
    // IsleOfSiptah, so SetAvailableEvents leaves it out.
    for (auto &row : rows) {
        if (!StartsWith(row.name, "EL_") || !siptahTags.count(NameString(ReadName(row.data + tagField.offset))))
            continue;
        auto mapAddress = row.data + mapField.offset;
        auto map = ReadName(mapAddress);
        auto levelsData = Get<uintptr_t>(row.data + levelsField.offset);
        auto levelCount = Get<int>(row.data + levelsField.offset + 8);
        if (map.index != plan.exiledLands.index || map.number != plan.exiledLands.number || !levelsData ||
            levelCount < 1 || levelCount > 8)
            continue;
        for (int i = 0; i < levelCount; ++i) {
            auto level = NameString(ReadName(levelsData + i * 8));
            if (!streamedLevels.count(Lower(level))) {
                plan.names.push_back({mapAddress, map, plan.isleOfSiptah});
                plan.skippedRows.push_back({{"row", row.name}, {"reason", "disabled_no_streaming_level:" + level}});
                break;
            }
        }
    }
    for (auto &row : rows) {
        if (!StartsWith(row.name, "Siptah_"))
            continue;
        auto tagAddress = row.data + tagField.offset, mapAddress = row.data + mapField.offset,
             regionAddress = row.data + regionField.offset;
        auto tag = ReadName(tagAddress), map = ReadName(mapAddress), region = ReadName(regionAddress);
        auto tagText = NameString(tag);
        if (!siptahTags.count(tagText))
            continue;
        if (map.index != plan.isleOfSiptah.index || map.number != plan.isleOfSiptah.number) {
            plan.skippedRows.push_back({{"row", row.name}, {"reason", "map_not_siptah:" + NameString(map)}});
            continue;
        }
        auto levelsData = Get<uintptr_t>(row.data + levelsField.offset);
        auto levelCount = Get<int>(row.data + levelsField.offset + 8);
        if (!levelsData || levelCount < 1 || levelCount > 8) {
            plan.skippedRows.push_back({{"row", row.name}, {"reason", "levels_not_supported"}});
            continue;
        }
        std::vector<NameWrite> writes;
        Json levels = Json::array();
        std::string missing;
        for (int i = 0; i < levelCount; ++i) {
            auto address = levelsData + i * 8;
            auto current = ReadName(address);
            auto wanted = "Siptah_" + NameString(current);
            auto found = streamedLevels.find(Lower(wanted));
            if (found == streamedLevels.end()) {
                missing = wanted;
                break;
            }
            writes.push_back({address, current, found->second});
            levels.push_back(NameString(found->second));
        }
        if (!missing.empty()) {
            plan.skippedRows.push_back({{"row", row.name}, {"reason", "left_off_no_streaming_level:" + missing}});
            continue;
        }
        writes.push_back({mapAddress, map, plan.exiledLands});
        auto regionText = NameString(region);
        if (exiledRegions.count(regionText))
            writes.push_back({regionAddress, region, plan.isleOfSiptah});
        if (tagText == "SnakeCult")
            writes.push_back({tagAddress, tag, *caravan});
        plan.names.insert(plan.names.end(), writes.begin(), writes.end());
        plan.siptahRows.push_back({{"row", row.name},
                                   {"type", tagText == "SnakeCult" ? "SnakeCultCaravan" : tagText},
                                   {"region", exiledRegions.count(regionText) ? "IsleOfSiptah" : regionText},
                                   {"levels", levels}});
    }
    auto tagStruct = Get<uintptr_t>(plan.tagData.object + 0x28);
    auto concurrency = RowField(Fields(tagStruct), "TagConcurrency_", "IntProperty", 4);
    for (auto &row : TableRows(plan.tagData.object)) {
        if (std::find(sorcererTags.begin(), sorcererTags.end(), row.name) == sorcererTags.end())
            continue;
        auto address = row.data + concurrency.offset;
        auto value = Get<int32_t>(address);
        plan.tagLimits[row.name] = std::max(value, worldEventsPerType.load());
        if (value < worldEventsPerType)
            plan.ints.push_back({address, value, worldEventsPerType});
    }
    if (plan.siptahRows.empty())
        Fail("no_siptah_rows_to_fix");
    std::lock_guard<std::mutex> lock(worldEventsMutex);
    worldEventsPlan = std::move(plan);
    worldEventsState = "planned";
    worldEventsPlanned = true;
}

// FFrame (UE5): FOutputDevice (0x10), then Node, Object, Code. A native thunk called from Blueprint gets the
// calling Blueprint function's frame, so Node is the caller. The offsets are confirmed before any use: the
// region thunk records them during a call to the manager's own SetAvailableEvents.
uintptr_t FrameNode(void *stack) {
    return *reinterpret_cast<uintptr_t *>(reinterpret_cast<uintptr_t>(stack) + 0x10);
}
void RegionThunk(void *context, void *stack, void *result) {
    originalRegionThunk(context, stack, result);
    if (!stack || !result || GetCurrentThreadId() != gameThreadId)
        return;
    if (frameProbe) {
        frameProbeNode = FrameNode(stack);
        frameProbeObject = *reinterpret_cast<uintptr_t *>(reinterpret_cast<uintptr_t>(stack) + 0x18);
        return;
    }
    auto name = reinterpret_cast<RawName *>(result);
    if (!worldEventsArmed || name->index != regionIsleOfSiptah.index || name->number != regionIsleOfSiptah.number)
        return;
    try {
        auto caller = FrameNode(stack);
        if (!caller)
            return;
        auto callerName = *reinterpret_cast<uint32_t *>(caller + 0x18);
        auto known = regionCallerNames.find(callerName);
        if (known == regionCallerNames.end()) {
            if (regionCallerNames.size() > 4096)
                regionCallerNames.clear();
            known = regionCallerNames.emplace(callerName, Name(engine.names, callerName) == "GetEventNameFromLevelName")
                        .first;
        }
        if (known->second) {
            *name = regionExiledLands;
            ++regionRewrites;
        }
    } catch (...) {
        ++worldEventsErrors;
    }
}
void TweakThunk(void *context, void *stack, void *result) {
    bool raise = false;
    if (worldEventsArmed && stack && result && GetCurrentThreadId() == gameThreadId &&
        FrameNode(stack) == startEventByTagFunction) {
        // StartEventByTag's only tweak read is GetIntGameTweak(N'ActiveEventsLimit'): EX_NameConst, then
        // the FScriptName's comparison index.
        auto code = *reinterpret_cast<const unsigned char **>(reinterpret_cast<uintptr_t>(stack) + 0x20);
        if (code && code[0] == 0x21) {
            uint32_t index{};
            memcpy(&index, code + 1, 4);
            if (!activeEventsLimitName && Name(engine.names, index) == "ActiveEventsLimit")
                activeEventsLimitName = index;
            raise = index && index == activeEventsLimitName;
        }
    }
    originalTweakThunk(context, stack, result);
    if (raise) {
        auto value = reinterpret_cast<int32_t *>(result);
        if (*value < worldEventsLimit) {
            *value = worldEventsLimit;
            ++limitRaises;
        }
    }
}
void NotPackagedThunk(void *context, void *stack, void *result) {
    originalPackagedThunk(context, stack, result);
    if (result)
        *reinterpret_cast<bool *>(result) = false;
}
uintptr_t &FunctionThunkSlot(uintptr_t function) {
    return *reinterpret_cast<uintptr_t *>(function + 0xd8);
}
uintptr_t NativeFunction(const char *className, const char *function) {
    auto fn = FindFunction(Class(className), function);
    if (!(fn.flags & 0x400) || !InExecutableSection(Get<uintptr_t>(fn.address + 0xd8), true))
        Fail(std::string("native_function_not_approved:") + function);
    return fn.address;
}
void CallWithoutParameters(uintptr_t object, const char *function) {
    auto fn = FindFunction(Get<uintptr_t>(object + 0x10), function);
    if (fn.size || !fn.parameters.empty())
        Fail(std::string("unexpected_parameters:") + function);
    alignas(16) std::array<unsigned char, 16> frame{};
    originalEvent(reinterpret_cast<void *>(object), reinterpret_cast<void *>(fn.address), frame.data());
}
std::vector<std::string> ActiveEventTypes(uintptr_t manager) {
    auto field = Member(manager, "ActiveEventTags");
    auto inner = ArrayInner(field);
    if (field.type != "ArrayProperty" || !inner || inner->type != "StrProperty" || inner->size != 16)
        Fail("active_event_tags_layout_not_approved");
    auto data = Get<uintptr_t>(manager + field.offset);
    auto count = Get<int>(manager + field.offset + 8);
    if (count < 0 || count > 1024)
        Fail("active_event_tags_size_not_supported");
    std::vector<std::string> tags;
    for (int i = 0; i < count; ++i)
        tags.push_back(ReadFString(data + i * 16));
    return tags;
}
// Switches each wanted type on that the manager lacks. Game thread.
void ForceWorldEventTypes() {
    auto manager = ResolveTarget(worldEventsManager);
    if (!ScalarMember<bool>(manager, "ActiveEventsReceived", "BoolProperty"))
        return; // Funcom's list first; the manager's own timers start only once it has arrived.
    auto have = ActiveEventTypes(manager);
    auto fn = FindFunction(worldEventsManager.klass, "DebugSetActiveEventTag");
    std::optional<Property> tagParameter, enabledParameter;
    for (auto &p : fn.parameters) {
        if (p.name == "Tag" && p.type == "StrProperty" && p.size == 16)
            tagParameter = p;
        if (p.name == "Enabled" && p.type == "BoolProperty" && p.size == 1 && p.boolMask == 0xff)
            enabledParameter = p;
    }
    if (fn.parameters.size() != 2 || !tagParameter || !enabledParameter || fn.size > 64)
        Fail("debug_set_active_event_tag_schema_mismatch");
    for (auto &type : worldEventsForcedTypes) {
        if (std::find(have.begin(), have.end(), type) != have.end())
            continue;
        // The Blueprint copies the tag into its own arrays; the frame's string stays ours.
        auto text = WideText(type);
        alignas(16) std::array<unsigned char, 64> frame{};
        struct {
            const wchar_t *data;
            int32_t count, capacity;
        } tag{text.data(), static_cast<int32_t>(text.size()), static_cast<int32_t>(text.size())};
        memcpy(frame.data() + tagParameter->offset, &tag, 16);
        frame[enabledParameter->offset] = 1;
        auto &slot = FunctionThunkSlot(packagedFunction);
        slot = reinterpret_cast<uintptr_t>(&NotPackagedThunk);
        try {
            originalEvent(reinterpret_cast<void *>(manager), reinterpret_cast<void *>(fn.address), frame.data());
        } catch (...) {
            slot = reinterpret_cast<uintptr_t>(originalPackagedThunk);
            throw;
        }
        slot = reinterpret_cast<uintptr_t>(originalPackagedThunk);
        ++forcedTypeCalls;
        LogRuntime("World events: switched on event type " + type);
    }
}
// Game thread: confirms the frame layout, applies the plan and starts using it.
void ApplyWorldEvents() {
    WorldEventsPlan plan;
    {
        std::lock_guard<std::mutex> lock(worldEventsMutex);
        if (!worldEventsPlan)
            return;
        plan = *worldEventsPlan;
    }
    auto manager = ResolveTarget(plan.manager);
    ResolveTarget(plan.eventData);
    ResolveTarget(plan.tagData);
    for (auto &write : plan.names) {
        auto current = ReadName(write.address);
        if (current.index != write.from.index || current.number != write.from.number)
            Fail("event_data_changed_before_apply");
    }
    for (auto &write : plan.ints)
        if (Get<int32_t>(write.address) != write.from)
            Fail("event_tag_data_changed_before_apply");
    regionFunction = NativeFunction("FuncomGenericLibrary", "GetRegionOfActor");
    tweakFunction = NativeFunction("GameTweakFunctionLibrary", "GetIntGameTweak");
    packagedFunction = NativeFunction("KismetSystemLibrary", "IsPackagedForDistribution");
    startEventByTagFunction = FindFunction(plan.manager.klass, "StartEventByTag").address;
    auto setAvailable = FindFunction(plan.manager.klass, "SetAvailableEvents").address;
    FindFunction(plan.manager.klass, "DebugSetActiveEventTag");
    regionExiledLands = plan.exiledLands;
    regionIsleOfSiptah = plan.isleOfSiptah;
    originalRegionThunk = reinterpret_cast<NativeThunk>(FunctionThunkSlot(regionFunction));
    originalTweakThunk = reinterpret_cast<NativeThunk>(FunctionThunkSlot(tweakFunction));
    originalPackagedThunk = reinterpret_cast<NativeThunk>(FunctionThunkSlot(packagedFunction));
    // SetAvailableEvents asks GetRegionOfActor(self) once per row; the thunk records the frame it gets.
    FunctionThunkSlot(regionFunction) = reinterpret_cast<uintptr_t>(&RegionThunk);
    frameProbe = true;
    frameProbeNode = frameProbeObject = 0;
    try {
        CallWithoutParameters(manager, "SetAvailableEvents");
    } catch (...) {
        frameProbe = false;
        FunctionThunkSlot(regionFunction) = reinterpret_cast<uintptr_t>(originalRegionThunk);
        throw;
    }
    frameProbe = false;
    if (frameProbeNode != setAvailable || frameProbeObject != manager) {
        FunctionThunkSlot(regionFunction) = reinterpret_cast<uintptr_t>(originalRegionThunk);
        Fail("blueprint_frame_layout_not_confirmed");
    }
    for (auto &write : plan.names)
        *reinterpret_cast<RawName *>(write.address) = write.to;
    for (auto &write : plan.ints)
        *reinterpret_cast<int32_t *>(write.address) = write.to;
    FunctionThunkSlot(tweakFunction) = reinterpret_cast<uintptr_t>(&TweakThunk);
    worldEventsManager = plan.manager;
    worldEventsArmed = true;
    CallWithoutParameters(manager, "SetAvailableEvents");
    {
        std::lock_guard<std::mutex> lock(worldEventsMutex);
        worldEventsState = "armed";
        worldEventsApplied = {{"siptahRows", plan.siptahRows},
                              {"skippedRows", plan.skippedRows},
                              {"perType", plan.tagLimits},
                              {"nameWrites", plan.names.size()},
                              {"intWrites", plan.ints.size()}};
    }
    worldEventsDone = true;
    LogRuntime("World events armed: " + std::to_string(plan.siptahRows.size()) + " Siptah placements on, " +
               std::to_string(plan.skippedRows.size()) + " placements without a streamed level off; at least " +
               std::to_string(worldEventsLimit.load()) + " events at once, " +
               std::to_string(worldEventsPerType.load()) + " per type");
}
void WorldEventsTick() {
    if (!worldEventsPlanned || worldEventsOff)
        return;
    if (!worldEventsDone) {
        try {
            ApplyWorldEvents();
        } catch (const std::exception &e) {
            worldEventsDone = true; // one attempt; a failure leaves the game as shipped
            std::lock_guard<std::mutex> lock(worldEventsMutex);
            worldEventsState = "failed";
            worldEventsProblem = e.what();
            LogRuntime(std::string("World events DISABLED: ") + e.what());
        }
        return;
    }
    if (!worldEventsArmed || worldEventsForcedTypes.empty() || GetTickCount64() < worldEventsNextForceMs)
        return;
    worldEventsNextForceMs = GetTickCount64() + 60000;
    try {
        ForceWorldEventTypes();
    } catch (const std::exception &e) {
        if (++worldEventsErrors <= 5)
            LogRuntime(std::string("World events: could not switch event types on: ") + e.what());
    }
}
// Worker thread, every 5 s until planned.
void WorldEventsPlanTick() {
    if (worldEventsOff || worldEventsPlanned || worldEventsPlanFailures >= 120)
        return;
    try {
        PlanWorldEvents();
    } catch (const std::exception &e) {
        std::string problem = e.what();
        bool waiting = problem == "waiting_for_event_manager";
        auto failures = ++worldEventsPlanFailures;
        std::lock_guard<std::mutex> lock(worldEventsMutex);
        worldEventsProblem = problem;
        if (!waiting && failures <= 3)
            LogRuntime("World events not planned yet: " + problem);
        if (failures >= 120) {
            worldEventsState = "failed";
            LogRuntime("World events DISABLED: " + problem);
        }
    }
}
// Settings: ConanPublicServerImprovements.ini in Saved\Config\WindowsServer if it's there, otherwise beside the DLL.
// Read at start and every 5 seconds after.
// A missing file, section or key uses the default: the three bug fixes on, every feature on.
// World event settings are read once, before the event tables are changed, so they need a restart.
std::filesystem::path SettingsPath() {
    auto config = ServerConfigDirectory(logDirectory) / L"ConanPublicServerImprovements.ini";
    if (GetFileAttributesW(config.c_str()) != INVALID_FILE_ATTRIBUTES)
        return config;
    return logDirectory / L"ConanPublicServerImprovements.ini";
}
std::wstring SettingText(const wchar_t *section, const wchar_t *key, const wchar_t *fallback) {
    wchar_t value[1024]{};
    GetPrivateProfileStringW(section, key, fallback, value, ARRAYSIZE(value), SettingsPath().c_str());
    return value;
}
std::string Utf8(const std::wstring &text) {
    if (text.empty())
        return {};
    auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                    nullptr);
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr,
                        nullptr);
    return result;
}
bool SettingBool(const wchar_t *section, const wchar_t *key, bool fallback) {
    auto value = SettingText(section, key, L"");
    for (auto &c : value)
        c = static_cast<wchar_t>(towlower(c));
    if (value == L"true" || value == L"1" || value == L"yes" || value == L"on")
        return true;
    if (value == L"false" || value == L"0" || value == L"no" || value == L"off")
        return false;
    return fallback;
}
int SettingInt(const wchar_t *section, const wchar_t *key, int fallback, int low, int high) {
    auto value = SettingText(section, key, L"");
    wchar_t *end{};
    auto number = wcstol(value.c_str(), &end, 10);
    if (value.empty() || *end || number < low || number > high)
        return fallback;
    return static_cast<int>(number);
}
std::mutex messageMutex;
std::string magiLimitMessage, siegeSupportMessage;
const char *defaultMagiLimitMessage = "You're carrying {held} Ophidian Magi's Caches, the most you can hold ({limit}). "
                                      "Open some before buying more.";
const char *defaultSiegeSupportMessage =
    "You can't place that on a trebuchet, ballista or siege foundation. Place it on your base instead.";
std::string ReplaceAll(std::string text, const std::string &from, const std::string &to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size())
        text.replace(at, from.size(), to);
    return text;
}
std::string MagiLimitMessage(int held, int limit) {
    std::lock_guard<std::mutex> lock(messageMutex);
    return ReplaceAll(ReplaceAll(magiLimitMessage, "{held}", std::to_string(held)), "{limit}", std::to_string(limit));
}
std::string SiegeSupportMessage() {
    std::lock_guard<std::mutex> lock(messageMutex);
    return siegeSupportMessage;
}
std::vector<ArenaBox> ReadExemptAreas() {
    std::vector<ArenaBox> boxes;
    for (int i = 1; i <= 20; ++i) {
        auto key = L"ExemptArea" + std::to_wstring(i);
        auto value = SettingText(L"ClaimBodyRule", key.c_str(), L"");
        if (value.empty())
            continue;
        double v[6]{};
        if (swscanf_s(value.c_str(), L"%lf , %lf , %lf , %lf , %lf , %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) !=
                6 ||
            v[0] > v[1] || v[2] > v[3] || v[4] > v[5]) {
            LogRuntime("Settings: ExemptArea" + std::to_string(i) +
                       " ignored, expected minX,maxX,minY,maxY,minZ,maxZ with each min below its max");
            continue;
        }
        boxes.push_back({v[0], v[1], v[2], v[3], v[4], v[5]});
    }
    return boxes;
}
// Worker thread. Logs a line only when a value changes, so the log shows what is in force.
std::string ReadEconomySettings();
extern std::atomic<bool> rconEconomyOn, settingsReadRequested, economyOn;
void ReadSettings() {
    static std::string last;
    bool exists = GetFileAttributesW(SettingsPath().c_str()) != INVALID_FILE_ATTRIBUTES;
    curseFixOff = !SettingBool(L"CorruptingCurseFix", L"Enabled", true);
    battlEyeKickGuardOff = !SettingBool(L"BattlEyeKickGuard", L"Enabled", true);
    battlEyeKickNoticeOff = !SettingBool(L"BattlEyeKickGuard", L"ShowKickMessage", true);
    accountRescueOff = !SettingBool(L"AccountRescue", L"Enabled", true);
    claimCorpseOff = !SettingBool(L"ClaimBodyRule", L"Enabled", true);
    claimCorpseLifeSpan = static_cast<float>(SettingInt(L"ClaimBodyRule", L"BodySeconds", 600, 30, 86400));
    auto boxes = ReadExemptAreas();
    siegeSupportOff = !SettingBool(L"SiegeSupportRule", L"Enabled", true);
    ramFixOff = !SettingBool(L"BatteringRamFix", L"Enabled", true);
    magiLimitOff = !SettingBool(L"MagiCacheLimit", L"Enabled", true);
    magiCacheLimit = SettingInt(L"MagiCacheLimit", L"Limit", magiCacheDefaultLimit, 1, 100000);
    buildingCheckOff = !SettingBool(L"StartupBuildingCheck", L"Enabled", true);
    rconCommandsOff = !SettingBool(L"RconCommands", L"Enabled", true);
    rconPlayerHelpOn = SettingBool(L"RconCommands", L"PlayerHelp", true);
    rconQuestFixesOn = SettingBool(L"RconCommands", L"QuestFixes", true);
    rconItemsOn = SettingBool(L"RconCommands", L"Items", true);
    rconEditsOn = SettingBool(L"RconCommands", L"Edits", true);
    rconEconomyOn = SettingBool(L"RconCommands", L"Economy", true);
    chatCommandsOn = SettingBool(L"ChatCommands", L"Enabled", true);
    chatHelpOn = SettingBool(L"ChatCommands", L"Help", true);
    chatTransmogOn = SettingBool(L"ChatCommands", L"Transmog", true);
    chatOpenCachesOn = SettingBool(L"ChatCommands", L"OpenCaches", true);
    chatShowCommands = SettingBool(L"ChatCommands", L"ShowCommandsInChat", true);
    {
        std::lock_guard<std::mutex> lock(messageMutex);
        magiLimitMessage = Utf8(SettingText(L"MagiCacheLimit", L"Message", L""));
        if (magiLimitMessage.empty())
            magiLimitMessage = defaultMagiLimitMessage;
        siegeSupportMessage = Utf8(SettingText(L"SiegeSupportRule", L"Message", L""));
        if (siegeSupportMessage.empty())
            siegeSupportMessage = defaultSiegeSupportMessage;
    }
    {
        std::lock_guard<std::mutex> lock(arenaMutex);
        arenaBoxes = boxes;
    }
    auto onOff = [](bool on) { return std::string(on ? "on" : "off"); };
    auto summary = std::string(exists ? (SettingsPath().parent_path() == logDirectory ? "from Binaries\\Win64; "
                                                                                      : "from Saved\\Config\\WindowsServer; ")
                                      : "no ConanPublicServerImprovements.ini, defaults in use; ") +
                   "Corrupting Curse fix " + onOff(!curseFixOff) + ", BattlEye kick guard " +
                   onOff(!battlEyeKickGuardOff) + " (message " + onOff(!battlEyeKickNoticeOff) +
                   "), account rescue " + onOff(!accountRescueOff) + ", claim body rule " + onOff(!claimCorpseOff) +
                   " (" + std::to_string(static_cast<int>(claimCorpseLifeSpan.load())) + " s), siege support rule " + onOff(!siegeSupportOff) +
                   ", battering ram fix " + onOff(!ramFixOff) +
                   ", Magi cache limit " + onOff(!magiLimitOff) + " (" + std::to_string(magiCacheLimit.load()) +
                   "), startup building check " + onOff(!buildingCheckOff) + ", RCON commands " +
                   (rconCommandsOff ? std::string("off")
                                    : "on (PlayerHelp " + onOff(rconPlayerHelpOn) + ", QuestFixes " +
                                          onOff(rconQuestFixesOn) + ", Items " + onOff(rconItemsOn) + ", Edits " +
                                          onOff(rconEditsOn) + ", Economy " + onOff(rconEconomyOn) + ")") +
                   ", chat commands " +
                   (chatCommandsOn ? "on (help " + onOff(chatHelpOn) + ", transmog " + onOff(chatTransmogOn) +
                                         ", opencaches " + onOff(chatOpenCachesOn) + ", shown in chat " +
                                         onOff(chatShowCommands) + ")"
                                   : std::string("off")) +
                   ", economy " + ReadEconomySettings();
    if (summary != last) {
        last = summary;
        LogRuntime("Settings: " + summary);
    }
}
// Read once at start: the event tables are changed once, so changes need a restart.
void ReadWorldEventsSettings() {
    worldEventsOff = !SettingBool(L"SiptahWorldEvents", L"Enabled", true);
    worldEventsLimit = SettingInt(L"SiptahWorldEvents", L"MaxActiveEvents", worldEventsDefaultLimit, 1, 20);
    worldEventsPerType = SettingInt(L"SiptahWorldEvents", L"MaxPerType", worldEventsDefaultPerType, 1, 4);
    worldEventsForcedTypes.clear();
    auto value = Utf8(SettingText(L"SiptahWorldEvents", L"ForcedTypes", L"all"));
    if (value == "all")
        worldEventsForcedTypes = sorcererTags;
    else {
        for (auto &c : value)
            if (c == ',')
                c = ' ';
        std::istringstream parts(value);
        std::string type;
        while (parts >> type)
            if (std::find(sorcererTags.begin(), sorcererTags.end(), type) != sorcererTags.end() &&
                std::find(worldEventsForcedTypes.begin(), worldEventsForcedTypes.end(), type) ==
                    worldEventsForcedTypes.end())
                worldEventsForcedTypes.push_back(type);
    }
    LogRuntime(worldEventsOff ? std::string("Settings: Siptah world events off")
                              : "Settings: Siptah world events on, at most " + std::to_string(worldEventsLimit.load()) +
                                    " at once and " + std::to_string(worldEventsPerType.load()) + " per type, " +
                                    std::to_string(worldEventsForcedTypes.size()) + " types forced on");
}
// Startup building check. Each building runs its full stability check (ABuildingBase::Validate) the first
// time a player wakes it, once per server run, all inside one frame: 20+ s on a big base. The game's own RCON
// command validateallbuildings queues every building at once while nobody is near, which costs 1-3 s in
// one frame and removes those stalls. It only queues the check: on our live server and test runs it has never
// removed a piece. The DLL runs it once after start, so servers without RCON scripts get it too.
// The RCON handler is found from its command name and called exactly as the RCON plugin calls it:
// bool handler(UWorld *world, const TArray<FString> *args, FString *reply).
using ValidateAllBuildingsFn = bool (*)(uintptr_t, const void *, void *);
ValidateAllBuildingsFn validateAllBuildings{};
std::atomic<uint64_t> buildingCheckRuns{0};
uint64_t buildingCheckDueMs = 0; // game thread only; 0 = waiting for the world
int buildingCheckAttempts = 0;
bool buildingCheckDone = false;
std::mutex buildingCheckMutex;
std::string buildingCheckResult; // buildingCheckMutex
constexpr uint64_t buildingCheckDelayMs = 30000;
constexpr int buildingCheckMaxAttempts = 10;

// rip-relative `lea <reg>, [target]` in code; modrm picks the register (0x0d rcx, 0x15 rdx).
std::vector<uintptr_t> LeaTo(uintptr_t target, unsigned char modrm) {
    std::vector<uintptr_t> found;
    for (auto section : engine.sections) {
        if (!section.executable)
            continue;
        std::vector<unsigned char> code(section.size);
        if (!Read(section.address, code.data(), code.size()))
            continue;
        for (size_t i = 0; i + 7 <= code.size(); ++i) {
            if (code[i] != 0x48 || code[i + 1] != 0x8d || code[i + 2] != modrm)
                continue;
            int32_t displacement{};
            memcpy(&displacement, &code[i + 3], 4);
            if (section.address + i + 7 + displacement == target)
                found.push_back(section.address + i);
        }
    }
    return found;
}
// Wide strings that stand alone (not the tail of a longer string).
std::vector<uintptr_t> StandaloneWide(const std::wstring &text) {
    std::vector<unsigned char> pattern(reinterpret_cast<const unsigned char *>(text.c_str()),
                                       reinterpret_cast<const unsigned char *>(text.c_str()) +
                                           (text.size() + 1) * sizeof(wchar_t));
    std::vector<uintptr_t> found;
    for (auto at : FindInSections(pattern, false)) {
        wchar_t before = 1;
        if (Read(at - 2, &before, 2) && before == 0)
            found.push_back(at);
    }
    return found;
}
// The game registers each RCON command the same way, here for validateallbuildings:
//   mov rax, [r14]; mov rsi, [rax + Register]             r14 = the RconPlugin module
//   lea rdx, handler;  lea rcx, [rsp+x]; call MakeDelegate
//   lea rdx, "Usage: validateallbuildings"; lea rcx, [rsp+x]; call FString(const TCHAR *)
//   lea rdx, "validateallbuildings";        lea rcx, [rsp+x]; call FName(const TCHAR *)
//   ...; mov r8, [rax]; ...; call rsi
struct CommandRegistration {
    uintptr_t nameLea{}, usageLea{}, handlerLea{}, handler{}, makeDelegate{}, makeString{}, makeName{};
    int32_t registerSlot{};
};
// `lea rdx, [rip+d]; lea rcx, [rsp+x]; call target` at `at`: the lea's target and the call's target.
bool LeaThenCall(uintptr_t at, uintptr_t *leaTarget, uintptr_t *callTarget) {
    unsigned char code[17]{};
    if (!Read(at, code, sizeof(code)) || code[0] != 0x48 || code[1] != 0x8d || code[2] != 0x15 || code[7] != 0x48 ||
        code[8] != 0x8d || code[9] != 0x4c || code[10] != 0x24 || code[12] != 0xe8)
        return false;
    int32_t lea{}, call{};
    memcpy(&lea, &code[3], 4);
    memcpy(&call, &code[13], 4);
    *leaTarget = at + 7 + lea;
    *callTarget = at + 17 + call;
    return InExecutableSection(*callTarget, true);
}
CommandRegistration FindValidateRegistration() {
    static std::optional<CommandRegistration> cached;
    if (cached)
        return *cached;
    auto names = StandaloneWide(L"validateallbuildings");
    auto usages = StandaloneWide(L"Usage: validateallbuildings");
    if (names.size() != 1 || usages.size() != 1)
        Fail("command_strings_not_found");
    auto nameRefs = LeaTo(names[0], 0x15);
    if (nameRefs.size() != 1)
        Fail("command_registrations:" + std::to_string(nameRefs.size()));
    CommandRegistration found;
    found.nameLea = nameRefs[0];
    uintptr_t target{};
    if (!LeaThenCall(found.nameLea, &target, &found.makeName))
        Fail("command_name_call_mismatch");
    // The handler lea is the last lea-then-call before the usage text, and the module slot load just before it.
    std::vector<unsigned char> code(0x80);
    auto from = found.nameLea - code.size();
    if (!Read(from, code.data(), code.size()))
        Fail("command_registration_unreadable");
    for (size_t i = 0; i + 17 <= code.size(); ++i) {
        uintptr_t call{};
        if (!LeaThenCall(from + i, &target, &call))
            continue;
        if (target == usages[0]) {
            found.usageLea = from + i;
            found.makeString = call;
        } else if (!found.usageLea) {
            found.handlerLea = from + i;
            found.handler = target;
            found.makeDelegate = call;
        }
    }
    if (!found.handler || !found.usageLea)
        Fail("command_handler_not_found");
    for (size_t i = 0; i + 7 <= code.size() && from + i < found.handlerLea; ++i)
        if (code[i] == 0x49 && code[i + 1] == 0x8b && code[i + 2] == 0x06 && code[i + 3] == 0x48 &&
            code[i + 4] == 0x8b && code[i + 5] == 0x70)
            found.registerSlot = code[i + 6];
    cached = found;
    return found;
}
// Worker thread, at start, after the BattlEye guard has read UWorld's AuthorityGameMode offset.
void ArmStartupBuildingCheck() {
    if (!worldGameModeOffset || !gameInstanceWorld)
        Fail("world_lookup_unavailable");
    auto registration = FindValidateRegistration();
    auto handler = registration.handler;
    DWORD64 base{};
    auto entry = RtlLookupFunctionEntry(handler, &base, nullptr);
    if (!entry || base != engine.imageBase || base + entry->BeginAddress != handler)
        Fail("command_handler_not_a_function");
    auto body = FunctionCode(handler);
    // mov r13, [rcx + AuthorityGameMode]: the world it is given must be the one we look up.
    bool readsGameMode = false;
    for (size_t i = 0; i + 7 <= body.size() && i < 0x40; ++i)
        if (body[i] == 0x4c && body[i + 1] == 0x8b && body[i + 2] == 0xa9) {
            int32_t offset{};
            memcpy(&offset, &body[i + 3], 4);
            readsGameMode = offset == worldGameModeOffset;
        }
    if (!readsGameMode)
        Fail("command_handler_world_mismatch");
    auto replies = StandaloneWide(L"Validating %d building actors");
    bool replyFound = false;
    for (auto reply : replies)
        for (auto lea : LeaTo(reply, 0x15))
            replyFound |= lea >= handler && lea < handler + body.size();
    if (!replyFound)
        Fail("command_handler_reply_mismatch");
    validateAllBuildings = reinterpret_cast<ValidateAllBuildingsFn>(handler);
    LogRuntime("Startup building check ready: validateallbuildings rva=" + std::to_string(handler - engine.imageBase));
}
// Game thread. Waits for the world, then 30 s, then queues every building once. A failed call or an
// unreadable reply is tried again, up to 10 times.
void StartupBuildingCheckTick() {
    if (buildingCheckDone || !validateAllBuildings)
        return;
    if (buildingCheckOff) {
        buildingCheckDone = true;
        return;
    }
    auto now = GetTickCount64();
    static uint64_t nextLookMs = 0; // Drain runs on many actor ticks a frame: look once a second
    if (now < nextLookMs)
        return;
    nextLookMs = now + 1000;
    uintptr_t world = 0;
    try {
        world = gameInstanceWorld(ValidatedBattlEyeInstance());
    } catch (...) {
        return; // no world yet
    }
    if (!buildingCheckDueMs) {
        buildingCheckDueMs = now + buildingCheckDelayMs;
        return;
    }
    if (now < buildingCheckDueMs)
        return;
    ++buildingCheckAttempts;
    // TArray<FString> args and FString reply, both empty. The reply's text is the game's allocation; it is
    // left as is (one short string per server run).
    alignas(16) unsigned char args[16]{}, reply[16]{};
    auto started = GetTickCount64();
    bool ok = validateAllBuildings(world, args, reply);
    auto took = GetTickCount64() - started;
    std::string text;
    try {
        text = Utf8(ReadFStringAt(reinterpret_cast<uintptr_t>(reply)));
    } catch (...) {
    }
    int count = -1;
    sscanf_s(text.c_str(), "Validating %d", &count);
    if (ok && count > 0) {
        buildingCheckDone = true;
        ++buildingCheckRuns;
        {
            std::lock_guard<std::mutex> lock(buildingCheckMutex);
            buildingCheckResult = "queued " + std::to_string(count) + " buildings at " + UtcNow();
        }
        LogRuntime("Startup building check: " + text + " queued in " + std::to_string(took) +
                   " ms; the game checks them over the next frames");
        return;
    }
    // The game thread doesn't tick while the map loads, so 0 here means the server has no buildings yet.
    if (ok && count == 0) {
        buildingCheckDone = true;
        {
            std::lock_guard<std::mutex> lock(buildingCheckMutex);
            buildingCheckResult = "no buildings to check";
        }
        LogRuntime("Startup building check: no buildings to check");
        return;
    }
    if (buildingCheckAttempts >= buildingCheckMaxAttempts) {
        buildingCheckDone = true;
        {
            std::lock_guard<std::mutex> lock(buildingCheckMutex);
            buildingCheckResult = "gave up: " + (text.empty() ? std::string("no reply") : text);
        }
        LogRuntime("Startup building check gave up: " + (text.empty() ? std::string("no reply") : text));
        return;
    }
    buildingCheckDueMs = now + buildingCheckDelayMs;
}
// RCON commands. Our own commands are registered with Funcom's RCON plugin exactly as the game registers its own
// (see FindValidateRegistration), so any RCON client can run them: `cpsi status` for now. The plugin calls a
// handler with (UWorld *, const TArray<FString> *args, FString *reply) and sends the reply back.
using MakeNameFn = void *(*)(void *, const wchar_t *);
using MakeNameAnsiFn = void *(*)(void *, const char *);
using MakeStringFn = void *(*)(void *, const wchar_t *);
using MakeDelegateFn = void *(*)(void *, const void *);
using ModuleManagerFn = uintptr_t (*)();
using LoadModuleFn = uintptr_t (*)(uintptr_t, uint64_t);
using RegisterCommandFn = void (*)(uintptr_t, void *, uint64_t, void *, void *);
using GameFreeFn = void (*)(void *);
struct RconApi {
    MakeNameFn makeName{};
    MakeNameAnsiFn makeNameAnsi{};
    MakeStringFn makeString{};
    MakeDelegateFn makeDelegate{};
    ModuleManagerFn moduleManager{};
    LoadModuleFn loadModule{};
    GameFreeFn gameFree{};
    int32_t registerSlot{};
} rcon;
void FreeGameMemory(void *data) {
    if (!rcon.gameFree)
        Fail("game_free_unavailable");
    rcon.gameFree(data);
}
std::atomic<bool> rconArmed{false}, rconRegistered{false};
std::atomic<uint64_t> rconCalls{0}, rconCallsOffGameThread{0};

// Worker thread, at start. Everything is read from the game's own registration code and checked.
void ArmRconCommands() {
    auto registration = FindValidateRegistration();
    if (registration.registerSlot <= 0 || registration.registerSlot % 8)
        Fail("register_slot_not_found");
    // The function holding the registrations starts with the module lookup:
    //   lea rdx, "RconPlugin"; lea rcx, [rbp+x]; call FName(const ANSICHAR *); mov rbx, [rax];
    //   call FModuleManager::Get; mov rdx, rbx; mov rcx, rax; call LoadModule; mov r14, rax
    DWORD64 base{};
    auto entry = RtlLookupFunctionEntry(registration.nameLea, &base, nullptr);
    if (!entry || base != engine.imageBase)
        Fail("registration_function_not_found");
    auto function = base + entry->BeginAddress;
    std::vector<unsigned char> code(std::min<size_t>(0x200, registration.nameLea - function));
    if (!Read(function, code.data(), code.size()))
        Fail("registration_function_unreadable");
    int matches = 0;
    for (size_t i = 0; i + 38 <= code.size(); ++i) {
        static const int shape[] = {0x48, 0x8d, 0x15, -1,   -1,   -1,   -1,   0x48, 0x8d, 0x4d, -1,   0xe8, -1,
                                    -1,   -1,   -1,   0x48, 0x8b, 0x18, 0xe8, -1,   -1,   -1,   -1,   0x48, 0x8b,
                                    0xd3, 0x48, 0x8b, 0xc8, 0xe8, -1,   -1,   -1,   -1,   0x4c, 0x8b, 0xf0};
        bool same = true;
        for (size_t k = 0; k < std::size(shape) && same; ++k)
            same = shape[k] < 0 || code[i + k] == shape[k];
        if (!same)
            continue;
        auto at = function + i;
        auto rel = [&](size_t offset) {
            int32_t value{};
            memcpy(&value, &code[i + offset], 4);
            return value;
        };
        char text[12]{};
        if (!Read(at + 7 + rel(3), text, sizeof(text)) || memcmp(text, "RconPlugin", 11))
            continue;
        rcon.makeNameAnsi = reinterpret_cast<MakeNameAnsiFn>(at + 16 + rel(12));
        rcon.moduleManager = reinterpret_cast<ModuleManagerFn>(at + 24 + rel(20));
        rcon.loadModule = reinterpret_cast<LoadModuleFn>(at + 35 + rel(31));
        ++matches;
    }
    if (matches != 1)
        Fail("module_lookup_matches:" + std::to_string(matches));
    // FMemory::Free, from the validateallbuildings handler's reply swap: mov rcx, [rbx]; test rcx, rcx; jz +5;
    // call Free.
    auto body = FunctionCode(registration.handler);
    std::set<uintptr_t> frees;
    for (size_t i = 0; i + 13 <= body.size(); ++i)
        if (body[i] == 0x48 && body[i + 1] == 0x8b && body[i + 2] == 0x0b && body[i + 3] == 0x48 &&
            body[i + 4] == 0x85 && body[i + 5] == 0xc9 && body[i + 6] == 0x74 && body[i + 7] == 0x05 &&
            body[i + 8] == 0xe8) {
            int32_t value{};
            memcpy(&value, &body[i + 9], 4);
            frees.insert(registration.handler + i + 13 + value);
        }
    if (frees.size() != 1 || !InExecutableSection(*frees.begin(), true))
        Fail("free_not_found");
    rcon.gameFree = reinterpret_cast<GameFreeFn>(*frees.begin());
    rcon.makeName = reinterpret_cast<MakeNameFn>(registration.makeName);
    rcon.makeString = reinterpret_cast<MakeStringFn>(registration.makeString);
    rcon.makeDelegate = reinterpret_cast<MakeDelegateFn>(registration.makeDelegate);
    rcon.registerSlot = registration.registerSlot;
    rconArmed = true;
}
// `cpsi json ...` (for admin tools): commands that list things also fill this with structured data.
thread_local Json *cpsiData = nullptr;
std::string FixState(bool off, bool ready) {
    return off ? "off" : ready ? "on" : "unavailable";
}
std::string CpsiStatus() {
    FILETIME created{}, exited{}, kernel{}, user{};
    std::string uptime = "?";
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        auto ticks = (ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart -
                      ULARGE_INTEGER{{created.dwLowDateTime, created.dwHighDateTime}}.QuadPart) /
                     10000000ULL;
        uptime = std::to_string(ticks / 3600) + "h " + std::to_string(ticks / 60 % 60) + "m";
    }
    std::string buildingCheck;
    {
        std::lock_guard<std::mutex> lock(buildingCheckMutex);
        buildingCheck = buildingCheckResult.empty() ? "waiting" : buildingCheckResult;
    }
    std::string events;
    {
        std::lock_guard<std::mutex> lock(worldEventsMutex);
        events = worldEventsState;
    }
    auto n = [](const std::atomic<uint64_t> &value) { return std::to_string(value.load()); };
    if (cpsiData) {
        uint64_t seconds = 0;
        if (uptime != "?") {
            FILETIME now{};
            GetSystemTimeAsFileTime(&now);
            seconds = (ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart -
                       ULARGE_INTEGER{{created.dwLowDateTime, created.dwHighDateTime}}.QuadPart) /
                      10000000ULL;
        }
        auto &d = *cpsiData;
        d["version"] = CPSI_VERSION;
        d["uptimeSeconds"] = seconds;
        d["runtimeEnabled"] = enabled.load();
        d["groups"] = {{"PlayerHelp", rconPlayerHelpOn.load()},
                       {"QuestFixes", rconQuestFixesOn.load()},
                       {"Items", rconItemsOn.load()},
                       {"Edits", rconEditsOn.load()},
                       {"Economy", rconEconomyOn.load()}};
        d["features"] = Json::array({
            {{"name", "Corrupting Curse fix"}, {"state", FixState(curseFixOff, buffStartName != 0)},
             {"counters", {{"clearsCorrected", cursePatched.load()}, {"selfRefreshesBlocked", curseSelfRefreshBlocked.load()}}}},
            {{"name", "BattlEye kick guard"}, {"state", FixState(battlEyeKickGuardOff, originalBattlEyeKick != nullptr)},
             {"counters", {{"kicksMadeSafe", battlEyeKicksGuarded.load()}, {"skipped", battlEyeKicksSkipped.load()},
                           {"messagesShown", battlEyeKickNotices.load()}}}},
            {{"name", "Account rescue"}, {"state", FixState(accountRescueOff, originalAccountDecide != nullptr)},
             {"counters", {{"accountsRescued", accountRescues.load()}}}},
            {{"name", "Startup building check"},
             {"state", buildingCheckOff ? std::string("off") : !validateAllBuildings ? "unavailable" : "on"},
             {"detail", buildingCheck}},
            {{"name", "Claim body rule"}, {"state", FixState(claimCorpseOff, originalRegisterCorpse != nullptr)},
             {"counters", {{"bodiesLimited", claimCorpseCut.load()}}}},
            {{"name", "Siege support rule"}, {"state", siegeSupportOff ? "off" : "on"},
             {"counters", {{"placementsRefused", siegePlacementsBlocked.load()}}}},
            {{"name", "Battering ram fix"}, {"state", ramFixOff ? "off" : "on"},
             {"counters", {{"ramsFixed", ramsFixed.load()}, {"errors", ramFixErrors.load()}}}},
            {{"name", "Magi cache limit"}, {"state", magiLimitOff ? "off" : "on"},
             {"detail", std::to_string(magiCacheLimit.load())},
             {"counters", {{"purchasesRefused", magiPurchasesBlocked.load()}}}},
            {{"name", "Siptah world events"}, {"state", worldEventsOff ? "off" : "on"}, {"detail", events}},
            {{"name", "Chat commands"}, {"state", chatCommandsOn ? "on" : "off"},
             {"detail", fullIntSetter ? "" : "!transmog unavailable"},
             {"counters", {{"run", chatCommandsRun.load()}}}}});
    }
    std::string text = std::string("ConanPublicServerImprovements ") + CPSI_VERSION + ", server up " + uptime +
                       (enabled ? "" : ", RUNTIME DISABLED") + "\n";
    text += "Corrupting Curse fix: " + FixState(curseFixOff, buffStartName != 0) + ", " + n(cursePatched) +
            " clears corrected, " + n(curseSelfRefreshBlocked) + " self-refreshes blocked\n";
    text += "BattlEye kick guard: " + FixState(battlEyeKickGuardOff, originalBattlEyeKick != nullptr) + ", " +
            n(battlEyeKicksGuarded) + " kicks made safe, " + n(battlEyeKicksSkipped) + " skipped, " +
            n(battlEyeKickNotices) + " messages shown\n";
    text += "Account rescue: " + FixState(accountRescueOff, originalAccountDecide != nullptr) + ", " +
            n(accountRescues) + " accounts rescued\n";
    text += "Startup building check: " +
            (buildingCheckOff ? std::string("off") : !validateAllBuildings ? "unavailable" : buildingCheck) + "\n";
    text += "Claim body rule: " + FixState(claimCorpseOff, originalRegisterCorpse != nullptr) + ", " +
            n(claimCorpseCut) + " bodies given the time limit\n";
    text += "Siege support rule: " + std::string(siegeSupportOff ? "off" : "on") + ", " +
            n(siegePlacementsBlocked) + " placements refused\n";
    text += "Battering ram fix: " + std::string(ramFixOff ? "off" : "on") + ", " + n(ramsFixed) +
            " rams made to wear normally" + (ramFixErrors ? ", " + n(ramFixErrors) + " errors" : "") + "\n";
    text += "Magi cache limit: " + std::string(magiLimitOff ? "off" : "on") + " (" +
            std::to_string(magiCacheLimit.load()) + "), " + n(magiPurchasesBlocked) + " purchases refused\n";
    text += "Siptah world events: " + std::string(worldEventsOff ? "off" : events) + "\n";
    text += "Chat commands: " + std::string(chatCommandsOn ? "on" : "off") + ", " + n(chatCommandsRun) + " run" +
            (fullIntSetter ? "" : ", !transmog unavailable") + "\n";
    text += "Counts are since the server started.";
    return text;
}
// Admin commands for RCON (cpsi ...). Ported from ConanCore's broker commands, with the same checks: every engine
// call goes through reflection with its schema checked, and every change is read back. Game thread only (RCON
// handlers run there). Commands that change something are off until their group is enabled in the ini.
[[maybe_unused]] Value None() {
    return {"NameProperty", 0, 8};
}
// A bitwise view of an FText owned by a default object that runtime code never reassigns.
// Only passed to const-reference parameters, so the callee can copy it but never frees ours.
Value BorrowedDefaultText(const std::string &className, const std::string &member) {
    auto object = Default(className);
    auto field = Member(object, member);
    if (field.type != "TextProperty" || field.size != 16 || field.arrayDim != 1)
        Fail("member_is_not_text:" + member);
    Value text("TextProperty", 0, 16, {}, std::vector<unsigned char>(16));
    if (!Read(object + field.offset, text.bytes.data(), 16) || !Get<uintptr_t>(object + field.offset))
        Fail("default_text_unavailable:" + member);
    return text;
}
bool BoolMember(uintptr_t object, const std::string &name) {
    auto field = Member(object, name);
    if (field.type != "BoolProperty" || field.arrayDim != 1 || !field.boolMask)
        Fail("member_schema_mismatch:" + name);
    return (Get<uint8_t>(object + field.offset + field.boolOffset) & field.boolMask) != 0;
}
// Character state by enumerator name. isAlive stays true after KillCharacter; m_CharacterState becomes Dead.
std::string CharacterState(uintptr_t character) {
    auto field = Member(character, "m_CharacterState");
    if (field.type != "EnumProperty" || field.size != 1 || field.arrayDim != 1)
        Fail("character_state_schema_mismatch");
    auto value = Get<uint8_t>(character + field.offset);
    for (auto &[name, number] : Enumerators(field))
        if (number == value)
            return name;
    Fail("character_state_unknown:" + std::to_string(value));
}
int IntStat(uintptr_t item, int stat) {
    return Return<int>(Invoke(item, "GetIntStat", {{"statID", Byte(stat)}}, "IntProperty", 4));
}
float FloatStat(uintptr_t item, int stat) {
    return Return<float>(Invoke(item, "GetFloatStat", {{"statID", Byte(stat)}}, "FloatProperty", 4));
}
int BaseTemplate(uintptr_t item) {
    for (auto name : {"TemplateId", "TemplateID", "ItemTemplateId", "ItemTemplateID"}) {
        try {
            auto property = Member(item, name);
            if (property.type != "IntProperty" || property.size != 4)
                Fail("base_template_schema_mismatch");
            return Get<int>(item + property.offset);
        } catch (const std::exception &e) {
            if (std::string(e.what()).rfind("member_not_found:", 0) != 0)
                throw;
        }
    }
    Fail("base_template_property_not_found");
}
int InventorySize(uintptr_t inventory) {
    auto property = Member(inventory, "ItemList");
    if (property.type != "ArrayProperty" || property.size != 16)
        Fail("inventory_array_schema_mismatch");
    auto count = Get<int>(inventory + property.offset + 8), capacity = Get<int>(inventory + property.offset + 12);
    if (count < 0 || count > 256 || capacity < count || capacity > 4096)
        Fail("inventory_size_not_supported");
    return count;
}
uintptr_t InventoryItem(uintptr_t inventory, int slot) {
    if (slot < 0 || slot >= InventorySize(inventory))
        Fail("inventory_slot_out_of_range");
    auto item = Return<uintptr_t>(Invoke(inventory, "GetItem", {{"Index", Int(slot)}}, "ObjectProperty", 8));
    if (item) {
        Ref(item, true);
        RequireClass(item, "GameItem");
    }
    return item;
}
uintptr_t Progression(uintptr_t character) {
    return ObjectCall(character, "GetProgressionSystem", {}, "ProgressionSystem");
}
uintptr_t RecipeBook(uintptr_t character) {
    return ObjectCall(character, "GetRecipeInventory", {{"canUseCheatInventory", Bool(false)}}, "RecipeManager");
}
bool FeatKnown(uintptr_t progression, int id) {
    return Return<uint8_t>(Invoke(progression, "IsFeatPurchased", {{"featTemplateID", Int(id)}}, "BoolProperty", 1));
}
bool RecipeKnown(uintptr_t recipes, int id) {
    return Return<uint8_t>(
        Invoke(recipes, "HasItemByTemplateID", {{"TemplateId", Int(id)}, {"quantity", Int(1)}}, "BoolProperty", 1));
}
// The game's own template factories return null for IDs absent from its tables.
bool TemplateExists(uintptr_t world, const char *factory, int id) {
    return Return<uintptr_t>(Invoke(Default("GameItemSpawner"), factory,
                                    {{"WorldContextObject", Object(world)}, {"TemplateId", Int(id)}}, "ObjectProperty",
                                    8)) != 0;
}
// The game's loot toast: the item's icon, name and quantity on the player's HUD.
void SendLootNotification(uintptr_t character, int templateId, int quantity) {
    Ref(character, true);
    RequireClass(character, "ConanCharacter");
    auto fn = FindFunction(Get<uintptr_t>(character + 0x10), "ClientHUDLootNotification");
    if ((fn.flags & (0x40u | 0x1000000u)) != (0x40u | 0x1000000u) || fn.size != 8 || fn.parameters.size() != 2 ||
        fn.parameters[0].type != "IntProperty" || fn.parameters[0].offset != 0 ||
        fn.parameters[1].type != "IntProperty" || fn.parameters[1].offset != 4)
        Fail("client_loot_notification_schema_mismatch");
    alignas(16) std::array<unsigned char, 8> frame{};
    memcpy(frame.data(), &templateId, 4);
    memcpy(frame.data() + 4, &quantity, 4);
    originalEvent(reinterpret_cast<void *>(character), reinterpret_cast<void *>(fn.address), frame.data());
}
// AddItemTemplate through the engine, verified by the inventory's own template count. Returns how many arrived.
int AddTemplate(uintptr_t inventory, int templateId, int quantity) {
    auto needed = Return<int>(Invoke(inventory, "GetSpaceNeededForItems",
                                     {{"TemplateId", Int(templateId)}, {"count", Int(quantity)}}, "IntProperty", 4));
    auto free = Return<int>(Invoke(inventory, "GetFreeSpaceCount", {}, "IntProperty", 4));
    if (needed < 0 || needed > free)
        Fail("not enough room in the backpack (needs " + std::to_string(needed) + " slots, " + std::to_string(free) +
             " free)");
    // AddItemTemplate adds at most one stack per call (one item for things that don't stack), so it is called
    // until the full amount is there or a call adds nothing.
    auto before = TemplateCount(inventory, templateId);
    int delivered = 0;
    for (int calls = 0; delivered < quantity && calls < 10000; ++calls) {
        Invoke(inventory, "AddItemTemplate",
               {{"TemplateId", Int(templateId)},
                {"Index", Int(-1)},
                {"Context", None()},
                {"quantity", Int(quantity - delivered)},
                {"loot", Bool(false)},
                {"durabilityPercentage", Float(1.0f)},
                {"durability", Float(-1.0f)}},
               "IntProperty", 4);
        auto now = TemplateCount(inventory, templateId) - before;
        if (now <= delivered)
            break;
        delivered = now;
    }
    if (delivered <= 0)
        Fail("the game added nothing (unknown template?)");
    return delivered;
}

// Quests (the companion/story quests in PlayerQuestStateComponent.m_ActiveQuests).
Property StructField(uintptr_t structure, const std::string &name, const std::string &type, int size) {
    std::set<uintptr_t> seen;
    for (auto s = structure; s && seen.size() < 8 && seen.insert(s).second; s = Get<uintptr_t>(s + 0x40))
        for (auto &p : Fields(s))
            if (p.name == name) {
                if (p.type != type || p.size != size || p.arrayDim != 1)
                    Fail("quest_schema_mismatch:" + name);
                return p;
            }
    Fail("quest_schema_mismatch:" + name);
}
uintptr_t StructOf(const Property &p, const std::string &expected) {
    auto structure = Get<uintptr_t>(p.address + 0x70);
    if (!structure || ObjectName(structure) != expected)
        Fail("quest_schema_mismatch:" + p.name);
    return structure;
}
std::pair<uintptr_t, int> ArrayStructOf(const Property &p, const std::string &expected) {
    auto inner = ArrayInner(p);
    if (!inner || inner->type != "StructProperty" || inner->size <= 0 || inner->size > 1024)
        Fail("quest_schema_mismatch:" + p.name);
    return {StructOf(*inner, expected), inner->size};
}
std::string NameText(RawName name) {
    auto text = NameString(name);
    if (text.empty())
        Fail("quest_name_unreadable");
    return text;
}
struct QuestLayout {
    int quests{}, questStride{}, questName{}, tasks{}, taskStride{}, taskName{}, count{};
};
QuestLayout ReadQuestLayout(uintptr_t component) {
    auto member = Member(component, "m_ActiveQuests");
    if (member.type != "StructProperty" || member.arrayDim != 1)
        Fail("quest_schema_mismatch:m_ActiveQuests");
    auto container = StructOf(member, "ActiveQuestStateArray");
    auto quests = StructField(container, "ActiveQuests", "ArrayProperty", 16);
    auto [questStruct, questStride] = ArrayStructOf(quests, "ActiveQuestState");
    auto tasks = StructField(questStruct, "ActiveTasks", "ArrayProperty", 16);
    auto [taskStruct, taskStride] = ArrayStructOf(tasks, "ActiveQuestTaskState");
    return {member.offset + quests.offset,
            questStride,
            StructField(questStruct, "QuestName", "NameProperty", 8).offset,
            tasks.offset,
            taskStride,
            StructField(taskStruct, "TaskName", "NameProperty", 8).offset,
            StructField(taskStruct, "CurrentAdvancementCount", "IntProperty", 4).offset};
}
struct ActiveTask {
    RawName quest, task;
    int count{};
};
// Copies a TArray's elements out of the engine; `header` is the array's {data, count, capacity}.
std::vector<unsigned char> ReadStructArray(const unsigned char *header, int stride, int limit, const char *what) {
    uintptr_t data{};
    int count{}, capacity{};
    memcpy(&data, header, 8);
    memcpy(&count, header + 8, 4);
    memcpy(&capacity, header + 12, 4);
    if (count < 0 || count > limit || capacity < count || (count && !data))
        Fail(std::string("array_unreadable:") + what);
    std::vector<unsigned char> bytes(static_cast<size_t>(count) * stride);
    if (count && !Read(data, bytes.data(), bytes.size()))
        Fail(std::string("array_unreadable:") + what);
    return bytes;
}
std::vector<ActiveTask> ActiveTasks(uintptr_t component, const QuestLayout &layout) {
    std::array<unsigned char, 16> header{};
    if (!Read(component + layout.quests, header.data(), header.size()))
        Fail("array_unreadable:ActiveQuests");
    std::vector<ActiveTask> result;
    auto quests = ReadStructArray(header.data(), layout.questStride, 64, "ActiveQuests");
    for (size_t at = 0; at < quests.size(); at += layout.questStride) {
        auto quest = quests.data() + at;
        RawName questName;
        memcpy(&questName, quest + layout.questName, 8);
        auto tasks = ReadStructArray(quest + layout.tasks, layout.taskStride, 64, "ActiveTasks");
        for (size_t t = 0; t < tasks.size(); t += layout.taskStride) {
            ActiveTask entry;
            entry.quest = questName;
            memcpy(&entry.task, tasks.data() + t + layout.taskName, 8);
            memcpy(&entry.count, tasks.data() + t + layout.count, 4);
            result.push_back(entry);
        }
    }
    return result;
}
Value QuestTaskIdValue(RawName quest, RawName task) {
    Value value("StructProperty", 0, 16, "QuestTaskId", std::vector<unsigned char>(16));
    memcpy(value.bytes.data(), &quest, 8);
    memcpy(value.bytes.data() + 8, &task, 8);
    return value;
}
uintptr_t QuestComponent(uintptr_t character) {
    return ObjectCall(character, "GetCachedQuestStateComponent", {}, "PlayerQuestStateComponent");
}
bool QuestCheck(uintptr_t component, const char *function, const ActiveTask &task) {
    return Return<uint8_t>(Invoke(component, function, {{"TaskId", QuestTaskIdValue(task.quest, task.task)}},
                                  "BoolProperty", 1)) != 0;
}

// Exiles' Journeys. JourneyData {Name, CurrentStep, Unlocked, CurrentStepCounter, NumSteps, ...} per journey in
// the journey component's m_JourneyData. CurrentStep < NumSteps is in progress, == NumSteps is complete and waiting
// for the player to claim the reward, NumSteps + 1 is claimed. A step is completed by the game's own server handler
// ServerCompleteCurrentStep(StepName), the routine the admin cheat JourneyComplete uses.
struct JourneyLayout {
    int journeys{}, stride{}, name{}, step{}, unlocked{}, counter{}, steps{};
};
JourneyLayout ReadJourneyLayout(uintptr_t component) {
    auto member = Member(component, "m_JourneyData");
    if (member.type != "ArrayProperty" || member.size != 16 || member.arrayDim != 1)
        Fail("journey_schema_mismatch:m_JourneyData");
    auto inner = ArrayInner(member);
    if (!inner || inner->type != "StructProperty" || inner->size != 48)
        Fail("journey_schema_mismatch:m_JourneyData");
    auto structure = Get<uintptr_t>(inner->address + 0x70);
    if (!structure || ObjectName(structure) != "JourneyData")
        Fail("journey_schema_mismatch:JourneyData");
    auto unlocked = StructField(structure, "Unlocked", "BoolProperty", 1);
    if (unlocked.boolMask != 0xff)
        Fail("journey_schema_mismatch:Unlocked");
    return {member.offset,
            inner->size,
            StructField(structure, "Name", "NameProperty", 8).offset,
            StructField(structure, "CurrentStep", "IntProperty", 4).offset,
            unlocked.offset,
            StructField(structure, "CurrentStepCounter", "IntProperty", 4).offset,
            StructField(structure, "NumSteps", "IntProperty", 4).offset};
}
struct JourneyEntry {
    RawName name;
    int step{}, counter{}, steps{};
    bool unlocked{};
};
std::vector<JourneyEntry> JourneyEntries(uintptr_t component, const JourneyLayout &layout) {
    std::array<unsigned char, 16> header{};
    if (!Read(component + layout.journeys, header.data(), header.size()))
        Fail("journey_array_unreadable");
    auto bytes = ReadStructArray(header.data(), layout.stride, 512, "m_JourneyData");
    std::vector<JourneyEntry> result;
    for (size_t at = 0; at < bytes.size(); at += layout.stride) {
        JourneyEntry entry;
        memcpy(&entry.name, bytes.data() + at + layout.name, 8);
        memcpy(&entry.step, bytes.data() + at + layout.step, 4);
        memcpy(&entry.counter, bytes.data() + at + layout.counter, 4);
        memcpy(&entry.steps, bytes.data() + at + layout.steps, 4);
        entry.unlocked = bytes[at + layout.unlocked] != 0;
        result.push_back(entry);
    }
    return result;
}
uintptr_t JourneyComponent(uintptr_t controller, uintptr_t character) {
    auto component = ObjectCall(Default("NewJourneyComponent"), "TryGetJourneyComponent",
                                {{"Controller", Object(controller)}}, "NewJourneyComponent");
    auto owner = Return<uintptr_t>(Invoke(component, "GetOwner", {}, "ObjectProperty", 8));
    if (owner != character && owner != controller)
        Fail("journey_component_owner_mismatch");
    return component;
}
const char *JourneyStatus(const JourneyEntry &entry) {
    if (entry.step > entry.steps)
        return "claimed";
    if (entry.step == entry.steps)
        return "complete, reward not claimed";
    return entry.unlocked ? "in progress" : "locked";
}
std::optional<JourneyEntry> FindJourney(uintptr_t component, const JourneyLayout &layout, RawName name) {
    for (auto &entry : JourneyEntries(component, layout))
        if (entry.name.index == name.index && entry.name.number == name.number)
            return entry;
    return std::nullopt;
}
Value NameArgument(RawName name) {
    uint64_t bits{};
    memcpy(&bits, &name, 8);
    return {"NameProperty", bits, 8};
}
RawName CurrentStepName(uintptr_t component, RawName journey) {
    auto bits = Return<uint64_t>(
        Invoke(component, "GetJourneyCurrentStepName", {{"Name", NameArgument(journey)}}, "NameProperty", 8));
    RawName step;
    memcpy(&step, &bits, 8);
    return step;
}
// ServerCompleteCurrentStep is a server RPC, which Invoke refuses, so it is called directly with its exact schema
// checked: the server runs a server RPC on its own component locally.
void CompleteCurrentStep(uintptr_t component, RawName step) {
    auto fn = FindFunction(Get<uintptr_t>(component + 0x10), "ServerCompleteCurrentStep");
    if ((fn.flags & (0x40u | 0x200000u)) != (0x40u | 0x200000u) || (fn.flags & (0x4000u | 0x1000000u)) ||
        fn.size != 8 || fn.parameters.size() != 1 || fn.parameters[0].type != "NameProperty" ||
        fn.parameters[0].offset != 0 || fn.parameters[0].size != 8)
        Fail("journey_step_handler_schema_mismatch");
    alignas(16) std::array<unsigned char, 16> frame{};
    memcpy(frame.data(), &step, 8);
    originalEvent(reinterpret_cast<void *>(component), reinterpret_cast<void *>(fn.address), frame.data());
}

// ---- RCON text interface ----
struct OnlinePlayer {
    uintptr_t state{}, controller{}, character{};
    int64_t characterId{};
    std::string name, platformName; // character name; account name on the platform (PlayerNamePrivate)
};
// The character's name. GetCharacterName returns an FString the game allocates, so it is freed with the game's
// own FMemory::Free (found for the RCON reply); without it the name is not read.
std::string CharacterName(uintptr_t character) {
    auto result = Invoke(character, "GetCharacterName", {}, "StrProperty", 16);
    for (auto &p : result.function.parameters)
        if (p.flags & 0x400) {
            uintptr_t data{};
            int32_t count{};
            memcpy(&data, result.bytes.data() + p.offset, 8);
            memcpy(&count, result.bytes.data() + p.offset + 8, 4);
            std::string name;
            if (data && count > 1 && count <= 256) {
                std::wstring wide(static_cast<size_t>(count - 1), L'\0');
                if (Read(data, wide.data(), wide.size() * sizeof(wchar_t)))
                    name = Utf8(wide);
            }
            if (data)
                FreeGameMemory(reinterpret_cast<void *>(data));
            return name;
        }
    Fail("return_missing");
}
std::vector<OnlinePlayer> OnlinePlayers() {
    std::vector<OnlinePlayer> players;
    for (auto state : PlayerStates()) {
        OnlinePlayer player;
        player.state = state;
        try {
            player.platformName = StringMember(state, "PlayerNamePrivate");
        } catch (...) {
        }
        player.controller = Return<uintptr_t>(Invoke(state, "GetPlayerController", {}, "ObjectProperty", 8));
        if (player.controller) {
            Ref(player.controller, true);
            RequireClass(player.controller, "ConanPlayerController");
        }
        auto pawn = PointerMember(state, "PawnPrivate");
        if (pawn && ClassIs(Get<uintptr_t>(pawn + 0x10), Class("ConanCharacter"))) {
            player.character = pawn;
            try {
                player.characterId = StableIdMember(pawn, "CharacterStableId");
            } catch (...) {
            }
            try {
                player.name = CharacterName(pawn);
            } catch (...) {
            }
        }
        if (player.name.empty())
            player.name = player.platformName;
        players.push_back(player);
    }
    return players;
}
// A player by character ID, character name or platform name (case ignored). Only online, spawned players.
OnlinePlayer FindPlayer(const std::string &token) {
    std::vector<OnlinePlayer> matches;
    for (auto &player : OnlinePlayers())
        if ((player.characterId && std::to_string(player.characterId) == token) || Lower(player.name) == Lower(token) ||
            (!player.platformName.empty() && Lower(player.platformName) == Lower(token)))
            matches.push_back(player);
    if (matches.empty())
        Fail("no spawned player '" + token + "': not online, or dead or respawning (cpsi players lists who is in)");
    if (matches.size() > 1)
        Fail("more than one player is called '" + token + "'; use their character ID");
    if (!matches[0].controller || !matches[0].character)
        Fail(matches[0].name + " has no character spawned yet");
    Ref(matches[0].character, true);
    RequireClass(matches[0].character, "ConanCharacter");
    return matches[0];
}
std::string Who(const OnlinePlayer &player) {
    return player.name + " (" + std::to_string(player.characterId) + ")";
}
std::string Coordinates(Vector3 at) {
    char text[96]{};
    snprintf(text, sizeof(text), "%.0f %.0f %.0f", at.x, at.y, at.z);
    return text;
}
// Splits a command line into words; "double quotes" keep a name with spaces together.
std::vector<std::string> SplitWords(const std::string &line) {
    std::vector<std::string> words;
    std::string word;
    bool quoted = false, any = false;
    for (char c : line) {
        if (c == '"') {
            quoted = !quoted;
            any = true;
        } else if (!quoted && isspace(static_cast<unsigned char>(c))) {
            if (any || !word.empty())
                words.push_back(word);
            word.clear();
            any = false;
        } else
            word += c;
    }
    if (any || !word.empty())
        words.push_back(word);
    return words;
}
// The RCON plugin splits on spaces and drops quote marks, so a name with spaces arrives as several words. Joins
// words[at..] into one when they spell an online player's name, longest name first.
void JoinPlayerName(std::vector<std::string> &words, size_t at) {
    if (at >= words.size())
        return;
    std::vector<std::string> names;
    for (auto &player : OnlinePlayers())
        for (auto &name : {player.name, player.platformName})
            if (name.find(' ') != std::string::npos)
                names.push_back(Lower(name));
    for (size_t end = words.size(); end > at + 1; --end) {
        std::string joined;
        for (size_t i = at; i < end; ++i)
            joined += (i == at ? "" : " ") + words[i];
        if (std::find(names.begin(), names.end(), Lower(joined)) != names.end()) {
            words[at] = joined;
            words.erase(words.begin() + static_cast<long>(at) + 1, words.begin() + static_cast<long>(end));
            return;
        }
    }
}
int PositiveInt(const std::string &text, const char *what, int high) {
    char *end{};
    auto value = strtol(text.c_str(), &end, 10);
    if (text.empty() || *end || value < 1 || value > high)
        Fail(std::string(what) + " must be a whole number from 1 to " + std::to_string(high));
    return static_cast<int>(value);
}
double Coordinate(const std::string &text) {
    char *end{};
    auto value = strtod(text.c_str(), &end);
    if (text.empty() || *end || !std::isfinite(value) || std::fabs(value) > 2000000)
        Fail("'" + text + "' is not a coordinate");
    return value;
}
void Need(const std::vector<std::string> &words, size_t count, const char *usage) {
    if (words.size() < count)
        Fail(std::string("usage: cpsi ") + usage);
}
std::string CmdPlayers() {
    auto players = OnlinePlayers();
    std::string text =
        std::to_string(players.size()) + " online. Character ID | character | platform name | clan | state | location";
    Json list = Json::array();
    for (auto &player : players) {
        Json row = {{"characterId", player.characterId ? std::to_string(player.characterId) : ""},
                    {"name", player.name},
                    {"platformName", player.platformName},
                    {"spawned", player.character != 0}};
        text += "\n" + (player.characterId ? std::to_string(player.characterId) : std::string("-")) + " | " +
                player.name + " | " + player.platformName + " | ";
        if (!player.character) {
            text += "- | not spawned | -";
            list.push_back(row);
            continue;
        }
        try {
            auto clan = StableIdMember(player.character, "CharacterGuildStableId");
            text += clan ? std::to_string(clan) : std::string("none");
            row["clanId"] = clan ? std::to_string(clan) : "";
        } catch (...) {
            text += "?";
        }
        try {
            auto state = CharacterState(player.character);
            text += " | " + state;
            row["state"] = state;
        } catch (...) {
            text += " | ?";
        }
        try {
            auto at = Location(player.character);
            text += " | " + Coordinates(at);
            row["location"] = {std::lround(at.x), std::lround(at.y), std::lround(at.z)};
        } catch (...) {
            text += " | ?";
        }
        list.push_back(row);
    }
    if (cpsiData)
        (*cpsiData)["players"] = list;
    return text;
}
// One item as the app shows it: template, stack, durability, armor (ItemFloatStat 4) and transmog look.
Json ItemJson(uintptr_t item, int slot) {
    Json row = {{"slot", slot}, {"templateId", BaseTemplate(item)}, {"count", IntStat(item, 1)}};
    auto maximum = FloatStat(item, 7);
    if (maximum > 0) {
        row["durability"] = std::lround(FloatStat(item, 8));
        row["maxDurability"] = std::lround(maximum);
    }
    auto armor = FloatStat(item, 4);
    if (armor > 0)
        row["armor"] = std::round(armor * 100) / 100;
    auto look = IntStat(item, 70);
    if (look > 0 && look != row["templateId"].get<int>())
        row["appearance"] = look;
    return row;
}
Json InventoryJson(uintptr_t inventory, int &used, std::string *lines) {
    auto size = InventorySize(inventory);
    Json items = Json::array();
    for (int slot = 0; slot < size; ++slot) {
        auto item = InventoryItem(inventory, slot);
        if (!item)
            continue;
        ++used;
        auto row = ItemJson(item, slot);
        if (lines) {
            *lines += "\nslot " + std::to_string(slot) + ": template " + std::to_string(row["templateId"].get<int>()) +
                      " x" + std::to_string(row["count"].get<int>());
            if (row.contains("durability"))
                *lines += ", durability " + std::to_string(row["durability"].get<long>()) + "/" +
                          std::to_string(row["maxDurability"].get<long>());
        }
        items.push_back(std::move(row));
    }
    return items;
}
std::string CmdInventory(const std::vector<std::string> &words) {
    Need(words, 2, "inventory <player> [backpack|equipment|hotbar|all]");
    auto player = FindPlayer(words[1]);
    auto which = words.size() > 2 ? Lower(words[2]) : std::string("backpack");
    if (which == "all") {
        // All three in one reply, so the app draws a character's whole inventory from one command.
        Json data = {{"characterId", std::to_string(player.characterId)}, {"name", player.name}};
        std::string text = "Inventory of " + Who(player) + ":";
        for (auto part : {"backpack", "equipment", "hotbar"}) {
            auto inventory = CharacterInventory(player.character, part);
            int used = 0;
            data[part] = InventoryJson(inventory, used, nullptr);
            auto free = Return<int>(Invoke(inventory, "GetFreeSpaceCount", {}, "IntProperty", 4));
            data[std::string(part) + "Free"] = free;
            data[std::string(part) + "Size"] = InventorySize(inventory);
            text += " " + std::string(part) + " " + std::to_string(used) + " items (" + std::to_string(free) + " free);";
        }
        if (cpsiData)
            *cpsiData = data;
        return text;
    }
    if (which != "backpack" && which != "equipment" && which != "hotbar")
        Fail("inventory must be backpack, equipment, hotbar or all");
    auto inventory = CharacterInventory(player.character, which);
    std::string lines;
    int used = 0;
    auto items = InventoryJson(inventory, used, &lines);
    auto free = Return<int>(Invoke(inventory, "GetFreeSpaceCount", {}, "IntProperty", 4));
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"name", player.name},
                     {"inventory", which}, {"freeSlots", free}, {"items", items}};
    return which + " of " + Who(player) + ": " + std::to_string(used) + " items, " + std::to_string(free) +
           " free slots" + lines;
}
constexpr double groundSearchHeight = 50000;
std::string CmdTeleport(const std::vector<std::string> &words) {
    Need(words, 3, "teleport <player> <x> <y> <z|ground>  or  cpsi teleport <player> <to player>");
    auto player = FindPlayer(words[1]);
    Vector3 target{};
    std::string where;
    // "ground": the map has no heights, so start high above the spot and let the game snap down to the ground.
    bool ground = false;
    if (words.size() >= 5) {
        ground = Lower(words[4]) == "ground";
        target = {Coordinate(words[2]), Coordinate(words[3]), ground ? groundSearchHeight : Coordinate(words[4])};
        if (ground) {
            char text[80]{};
            snprintf(text, sizeof(text), "%.0f %.0f (ground)", target.x, target.y);
            where = text;
        } else {
            where = Coordinates(target);
        }
    } else {
        auto other = FindPlayer(words[2]);
        if (other.character == player.character)
            Fail("that is the same player");
        target = Location(other.character);
        target.z += 100; // beside them, not inside them
        where = Who(other);
    }
    Invoke(player.controller, "TeleportPlayerServer",
           {{"TargetLocation", Triple("Vector", target)},
            {"TargetRotation", Triple("Rotator", {0, 0, 0})},
            {"RunCheatCheck", Bool(false)},
            {"SnapToGround", Bool(ground)},
            {"ForceTeleportClients", Bool(true)},
            {"UsePawnRotationInstead", Bool(true)}},
           "", 0);
    auto after = Location(player.character);
    auto distance = std::sqrt((after.x - target.x) * (after.x - target.x) + (after.y - target.y) * (after.y - target.y) +
                              (after.z - target.z) * (after.z - target.z));
    if (ground)
        return "Teleported " + Who(player) + " to " + where + "; the game has them at " + Coordinates(after) + ".";
    return "Teleported " + Who(player) + " to " + where +
           (distance < 200 ? std::string(".") : "; the game has them at " + Coordinates(after) + " so far.");
}
std::string CmdMessage(const std::vector<std::string> &words, bool popup) {
    Need(words, 3, popup ? "popup <player> <text>" : "message <player|all> <text>");
    std::string text;
    for (size_t i = 2; i < words.size(); ++i)
        text += (i == 2 ? "" : " ") + words[i];
    if (text.empty())
        Fail("no message text");
    if (popup) {
        auto player = FindPlayer(words[1]);
        SendMessageBox(player.controller, "Message from the server", text);
        return "Message box sent to " + Who(player) + ".";
    }
    if (Lower(words[1]) == "all") {
        int sent = 0;
        for (auto &player : OnlinePlayers())
            if (player.controller) {
                SendChat(player.controller, "Global", "Server", text);
                ++sent;
            }
        return "Message sent to " + std::to_string(sent) + " players.";
    }
    auto player = FindPlayer(words[1]);
    SendChat(player.controller, "Global", "Server", text);
    return "Message sent to " + Who(player) + ".";
}
std::string CmdKill(const std::vector<std::string> &words) {
    Need(words, 2, "kill <player>");
    auto player = FindPlayer(words[1]);
    if (CharacterState(player.character) == "Dead")
        return Who(player) + " is already dead.";
    // The generic damage path ignores uninstigated damage; KillCharacter is the game's own death path.
    Invoke(player.character, "KillCharacter",
           {{"HitLocation", Byte(0)},
            {"killerNameInput", BorrowedDefaultText("ConanCharacter", "m_KillerName")},
            {"killer", Object(0)},
            {"OverridingCauseOfDeath", Value("StructProperty", 0, 8, "ECauseOfDeath", std::vector<unsigned char>(8))},
            {"StateChangeDelay", Float(0)},
            {"DamageCauser", Object(0)}},
           "IntProperty", 4);
    return "Killed " + Who(player) + " (state now " + CharacterState(player.character) + ").";
}
std::string CmdGiveItem(const std::vector<std::string> &words) {
    Need(words, 3, "giveitem <player> <template id> [count]");
    auto player = FindPlayer(words[1]);
    auto templateId = PositiveInt(words[2], "template id", INT32_MAX);
    auto count = words.size() > 3 ? PositiveInt(words[3], "count", 10000) : 1;
    auto delivered = AddTemplate(CharacterInventory(player.character, "backpack"), templateId, count);
    try {
        SendLootNotification(player.character, templateId, delivered);
    } catch (...) {
    }
    return "Gave " + Who(player) + " " + std::to_string(delivered) + " x template " + std::to_string(templateId) +
           (delivered == count ? std::string(".") : " (asked for " + std::to_string(count) + ").");
}
std::string CmdLearn(const std::vector<std::string> &words, bool feat) {
    Need(words, 3, feat ? "learnfeat <player> <feat id>" : "learnrecipe <player> <recipe id>");
    auto player = FindPlayer(words[1]);
    auto id = PositiveInt(words[2], feat ? "feat id" : "recipe id", INT32_MAX);
    auto target = feat ? Progression(player.character) : RecipeBook(player.character);
    auto known = [&] { return feat ? FeatKnown(target, id) : RecipeKnown(target, id); };
    auto what = std::string(feat ? "feat " : "recipe ") + std::to_string(id);
    if (known())
        return Who(player) + " already knows " + what + ".";
    if (!TemplateExists(player.character, feat ? "SpawnFeatItem" : "SpawnRecipeItem", id))
        Fail("the game has no " + what);
    if (feat)
        Invoke(target, "ServerForceLearnFeat",
               {{"featTemplateID", Int(id)},
                {"fromNPC", Bool(false)},
                {"suppressReports", Bool(false)},
                {"bUpdateJourneys", Bool(true)}},
               "", 0);
    else
        Invoke(target, "ServerLearnRecipe",
               {{"WorldContextObject", Object(player.character)}, {"RecipeTemplateID", Int(id)}}, "", 0);
    if (!known())
        Fail("the game did not apply it");
    return Who(player) + " learned " + what + ".";
}
std::string CmdQuests(const std::vector<std::string> &words) {
    Need(words, 2, "quests <player>");
    auto player = FindPlayer(words[1]);
    auto component = QuestComponent(player.character);
    auto tasks = ActiveTasks(component, ReadQuestLayout(component));
    std::string text = "Active quest tasks of " + Who(player) + ": " + std::to_string(tasks.size());
    if (BoolMember(component, "bBlockRequestingNPCSpawns"))
        text += " (quest NPC spawn requests are blocked for this player)";
    Json list = Json::array();
    for (auto &task : tasks) {
        auto canAdvance = QuestCheck(component, "K2_CanAdvanceTask", task);
        list.push_back({{"quest", NameText(task.quest)}, {"task", NameText(task.task)}, {"count", task.count},
                        {"canAdvance", canAdvance}});
        text += "\n" + NameText(task.quest) + " " + NameText(task.task) + ", count " + std::to_string(task.count) +
                (canAdvance ? ", can advance" : ", cannot advance now");
    }
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"name", player.name},
                     {"npcSpawnsBlocked", BoolMember(component, "bBlockRequestingNPCSpawns")}, {"tasks", list}};
    return text;
}
// Advances one active task through the game's AdvanceTask, up to `times` times while it stays active.
std::string CmdQuestAdvance(const std::vector<std::string> &words) {
    Need(words, 4, "questadvance <player> <quest> <task> [times]");
    auto player = FindPlayer(words[1]);
    auto times = words.size() > 4 ? PositiveInt(words[4], "times", 100) : 1;
    auto component = QuestComponent(player.character);
    auto layout = ReadQuestLayout(component);
    std::optional<ActiveTask> target;
    for (auto &task : ActiveTasks(component, layout))
        if (Lower(NameText(task.quest)) == Lower(words[2]) && Lower(NameText(task.task)) == Lower(words[3]))
            target = task;
    if (!target)
        Fail("that task is not active for " + Who(player) + " (see cpsi quests)");
    auto label = NameText(target->quest) + " " + NameText(target->task);
    if (!QuestCheck(component, "K2_CanAdvanceTask", *target))
        return "Not advanced: the game says " + label + " cannot advance now.";
    int advanced = 0;
    while (advanced < times) {
        if (!QuestCheck(component, "AdvanceTask", *target))
            break;
        ++advanced;
        if (!QuestCheck(component, "IsTaskActive", *target))
            break;
    }
    if (!advanced)
        return "Not advanced: the game refused to advance " + label + ".";
    auto active = QuestCheck(component, "IsTaskActive", *target);
    std::string text = "Advanced " + label + " " + std::to_string(advanced) + " time(s) for " + Who(player) + "; ";
    if (active)
        text += "still active, count " +
                std::to_string(Return<int>(Invoke(component, "GetTaskCurrentCount",
                                                  {{"TaskId", QuestTaskIdValue(target->quest, target->task)}},
                                                  "IntProperty", 4))) +
                ".";
    else
        text += "task finished.";
    return text;
}
// The quest blueprint's RequestDesiredNPCSBP: asks the game to spawn the NPCs the player's active tasks need.
std::string CmdQuestNpcs(const std::vector<std::string> &words) {
    Need(words, 2, "questnpcs <player>");
    auto player = FindPlayer(words[1]);
    auto component = QuestComponent(player.character);
    if (BoolMember(component, "bBlockRequestingNPCSpawns"))
        return "Not requested: quest NPC spawn requests are blocked for " + Who(player) + ".";
    Invoke(component, "RequestDesiredNPCSBP", {}, "", 0);
    return "Asked the game to spawn the quest NPCs " + Who(player) + " needs.";
}
std::string JourneyLine(uintptr_t component, const JourneyEntry &entry) {
    std::string text = NameText(entry.name) + ": " + JourneyStatus(entry) + ", step " + std::to_string(entry.step) +
                       " of " + std::to_string(entry.steps);
    if (entry.step < entry.steps) {
        auto step = CurrentStepName(component, entry.name);
        if (step.index)
            text += " (" + NameText(step) + ")";
    }
    return text;
}
std::string CmdJourneys(const std::vector<std::string> &words) {
    Need(words, 2, "journeys <player>");
    auto player = FindPlayer(words[1]);
    auto component = JourneyComponent(player.controller, player.character);
    auto entries = JourneyEntries(component, ReadJourneyLayout(component));
    std::string text = "Journeys of " + Who(player) + ": " + std::to_string(entries.size());
    Json list = Json::array();
    for (auto &entry : entries) {
        text += "\n" + JourneyLine(component, entry);
        if (cpsiData) {
            Json row = {{"journey", NameText(entry.name)}, {"status", JourneyStatus(entry)},
                        {"step", entry.step}, {"steps", entry.steps}, {"unlocked", entry.unlocked}};
            if (entry.step < entry.steps) {
                auto step = CurrentStepName(component, entry.name);
                if (step.index)
                    row["currentStep"] = NameText(step);
            }
            list.push_back(row);
        }
    }
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"name", player.name}, {"journeys", list}};
    return text;
}
// Completes the journey's current step, or every remaining step, one game call at a time, each read back. Stops
// as soon as a call changes nothing. A finished journey is left for the player to claim.
std::string CmdJourneyComplete(const std::vector<std::string> &words, bool whole) {
    Need(words, 3, whole ? "journeycomplete <player> <journey>" : "journeystep <player> <journey>");
    auto player = FindPlayer(words[1]);
    auto component = JourneyComponent(player.controller, player.character);
    auto layout = ReadJourneyLayout(component);
    std::optional<JourneyEntry> target;
    for (auto &entry : JourneyEntries(component, layout))
        if (Lower(NameText(entry.name)) == Lower(words[2]))
            target = entry;
    if (!target)
        Fail("no journey '" + words[2] + "' (see cpsi journeys)");
    auto current = *target;
    if (current.step >= current.steps)
        return "Nothing to do: " + JourneyLine(component, current) + ".";
    if (!current.unlocked && !BoolMember(component, "m_bAllowPassiveJourneyProgress"))
        return "Not done: " + NameText(current.name) + " is locked for " + Who(player) + ".";
    int calls = 0, stepsCompleted = 0;
    const int callLimit = whole ? 1000 : 200;
    std::string stopped;
    while (current.step < current.steps && calls < callLimit) {
        auto step = CurrentStepName(component, current.name);
        if (!step.index) {
            stopped = "the game has no current step";
            break;
        }
        CompleteCurrentStep(component, step);
        ++calls;
        auto after = FindJourney(component, layout, current.name);
        if (!after)
            Fail("journey_vanished");
        if (after->step == current.step && after->counter == current.counter) {
            stopped = "the game did not progress it";
            break;
        }
        auto stepChanged = after->step != current.step;
        if (stepChanged)
            ++stepsCompleted;
        current = *after;
        if (!whole && stepChanged)
            break;
    }
    std::string text = "Completed " + std::to_string(stepsCompleted) + " step(s) of " + NameText(current.name) +
                       " for " + Who(player) + " (step " + std::to_string(target->step) + " -> " +
                       std::to_string(current.step) + "); now " + JourneyLine(component, current) + ".";
    if (!stopped.empty() && !stepsCompleted)
        text = "Not done: " + stopped + ". " + JourneyLine(component, current) + ".";
    return text;
}

// World events running now, from the event manager (BP_EventManager_C): ActiveEventNames and CooldownEventNames.
std::vector<std::string> EventNames(uintptr_t manager, const char *member) {
    auto field = Member(manager, member);
    if (field.type != "ArrayProperty" || field.size != 16)
        Fail(std::string("event_names_layout_not_approved:") + member);
    auto data = Get<uintptr_t>(manager + field.offset);
    auto count = Get<int32_t>(manager + field.offset + 8);
    if (count < 0 || count > 256 || (count && !data))
        Fail("event_names_out_of_range");
    std::vector<std::string> names;
    for (int32_t i = 0; i < count; ++i) {
        auto name = NameString(ReadName(data + 8 * static_cast<uintptr_t>(i)));
        if (!name.empty() && name != "None")
            names.push_back(name);
    }
    return names;
}
std::string CmdEvents() {
    uintptr_t manager = 0;
    if (worldEventsManager.object)
        try {
            manager = ResolveTarget(worldEventsManager);
        } catch (...) {
        }
    if (!manager) {
        std::vector<uintptr_t> found;
        std::map<uintptr_t, bool> isManagerClass;
        Snapshot([&](uintptr_t object, uintptr_t klass, uint32_t flags, Handle) {
            if (flags & (0x10 | 0x20))
                return;
            auto known = isManagerClass.find(klass);
            if (known == isManagerClass.end())
                known = isManagerClass.emplace(klass, ObjectName(klass) == "BP_EventManager_C").first;
            if (known->second)
                found.push_back(object);
        });
        if (found.size() != 1)
            return found.empty() ? "No event manager in this world yet." : "More than one event manager; not read.";
        manager = found[0];
    }
    auto active = EventNames(manager, "ActiveEventNames");
    auto cooling = EventNames(manager, "CooldownEventNames");
    if (cpsiData)
        *cpsiData = {{"active", active}, {"cooldown", cooling}};
    std::string text = "World events running: " + std::to_string(active.size());
    for (auto &name : active)
        text += "\n" + name;
    text += "\nCooling down: " + std::to_string(cooling.size());
    for (auto &name : cooling)
        text += "\n" + name;
    return text;
}
// ---- Character sheet (cpsi character) ----
// Calls a reflected function whose result is a numeric output parameter (Blueprint functions such as GetArmor return
// that way) and reads it by name. Read-only functions only.
double OutCall(uintptr_t target, const std::string &function, const std::string &output) {
    invokeAllowsNumericOut = true;
    Result result;
    try {
        result = Invoke(target, function, {}, "", 0, true);
    } catch (...) {
        invokeAllowsNumericOut = false;
        throw;
    }
    invokeAllowsNumericOut = false;
    for (auto &p : result.function.parameters)
        if (_stricmp(p.name.c_str(), output.c_str()) == 0) {
            auto at = result.bytes.data() + p.offset;
            if (p.type == "DoubleProperty" && p.size == 8) {
                double v;
                memcpy(&v, at, 8);
                return v;
            }
            if (p.type == "FloatProperty" && p.size == 4) {
                float v;
                memcpy(&v, at, 4);
                return v;
            }
            if (p.type == "IntProperty" && p.size == 4) {
                int v;
                memcpy(&v, at, 4);
                return v;
            }
            if ((p.type == "ByteProperty" || p.type == "BoolProperty") && p.size == 1)
                return *at;
            Fail("output_type_not_supported:" + p.type);
        }
    Fail("output_not_found:" + output);
}
// Every character stat the game has, by its enum name, through ConanCharacter.GetIntStat / GetFloatStat(statID, Mode).
Json CharacterStats(uintptr_t character, bool floats, int mode) {
    auto function = floats ? "GetFloatStat" : "GetIntStat";
    auto fn = FindFunction(Get<uintptr_t>(character + 0x10), function);
    const Property *statParameter = nullptr;
    for (auto &p : fn.parameters)
        if (_stricmp(p.name.c_str(), "statID") == 0)
            statParameter = &p;
    if (!statParameter || statParameter->size != 1)
        Fail("stat_parameter_schema_mismatch");
    Json stats = Json::object();
    for (auto &[name, value] : Enumerators(*statParameter)) {
        if (value < 0 || value > 254 || name.find("MAX") != std::string::npos || name.find("Count") != std::string::npos)
            continue;
        try {
            auto result = Invoke(character, function,
                                 {{"statID", Value(statParameter->type, static_cast<uint64_t>(value), 1)},
                                  {"Mode", Byte(mode)}},
                                 floats ? "FloatProperty" : "IntProperty", 4, true);
            auto key = name.substr(name.rfind(':') == std::string::npos ? 0 : name.rfind(':') + 1);
            if (floats) {
                auto v = Return<float>(result);
                if (std::isfinite(v))
                    stats[key] = std::round(v * 100) / 100;
            } else {
                stats[key] = Return<int>(result);
            }
        } catch (...) {
        }
    }
    return stats;
}
std::string CmdCharacter(const std::vector<std::string> &words) {
    Need(words, 2, "character <player> [mode]");
    auto player = FindPlayer(words[1]);
    int mode = words.size() > 2 ? std::stoi(words[2]) : 0;
    auto character = player.character;
    Ref(character, true);
    Json data = {{"characterId", std::to_string(player.characterId)}, {"name", player.name}, {"mode", mode}};
    data["int"] = CharacterStats(character, false, mode);
    data["float"] = CharacterStats(character, true, mode);
    // The game's own combat numbers (the Blueprint functions its character sheet uses).
    Json combat = Json::object(), errors = Json::object();
    auto read = [&](const char *key, auto &&get) {
        try {
            auto v = get();
            if (std::isfinite(v))
                combat[key] = std::round(v * 100) / 100;
        } catch (const std::exception &e) {
            errors[key] = e.what();
        }
    };
    read("armor", [&] { return OutCall(character, "GetArmor", "Total Armor"); });
    read("bonusArmor", [&] { return OutCall(character, "GetBonusArmor", "BonusArmor"); });
    read("armorWeight", [&] { return OutCall(character, "GetArmorWeight", "ArmorWeight"); });
    read("bonusDamageMelee", [&] {
        return Return<double>(Invoke(character, "GetBonusDamageMelee", {}, "DoubleProperty", 8, true));
    });
    read("bonusDamageRanged", [&] {
        return Return<double>(Invoke(character, "GetBonusDamageRanged", {}, "DoubleProperty", 8, true));
    });
    read("staminaRegen", [&] { return Return<float>(Invoke(character, "GetStaminaRegen", {}, "FloatProperty", 4, true)); });
    read("encumbranceSpeed", [&] { return OutCall(character, "GetEncumbranceSpeedMultiplier", "Out Speed"); });
    data["combat"] = combat;
    if (!errors.empty())
        data["errors"] = errors;
    try {
        data["level"] = Return<int>(Invoke(Progression(character), "GetLevel", {}, "IntProperty", 4));
    } catch (...) {
    }
    if (cpsiData)
        *cpsiData = data;
    std::string text = "Character sheet of " + Who(player) + " (mode " + std::to_string(mode) + "):";
    for (auto &[key, value] : combat.items())
        text += "\n" + key + " " + value.dump();
    for (auto part : {"int", "float"})
        for (auto &[key, value] : data[part].items())
            text += "\n" + std::string(part) + " " + key + " " + value.dump();
    return text;
}
// ---- Container contents by owner (cpsi containers) ----
// Every placeable (chests, vaults, crafting stations) carries its owner's stable ID (OwnerStableId: the clan ID, or
// the character ID for personal builds; the game database's buildings.owner_id). Its items are in the ItemInventory
// objects its members point at (PlaceableInventory, CraftingIngredientsInventory, ThrallInventory, ...).
// Reading every slot of a big clan's containers is thousands of game calls, so a count runs as a job: the start lists
// the containers, then Drain reads them a few milliseconds per tick. Read-only. Game thread only.
bool ClassChainHas(uintptr_t klass, const char *name) {
    std::set<uintptr_t> seen;
    for (auto k = klass; k && seen.size() < 64 && seen.insert(k).second; k = Get<uintptr_t>(k + 0x40))
        if (ObjectName(k) == name)
            return true;
    return false;
}
struct ContainerCount {
    Handle placeable;
    std::string name, kind;
    int templateId{};
    Vector3 at{};
    Json items = Json::array(); // {templateId, count, compartment}
    bool read{}, gone{};
};
// Per class, once: is it a placeable, and where is its owner ID. Each object then costs one read.
// What a class is to an owner scan: a placeable (OwnerStableId) or a follower's thrall component (OwnerUniqueID,
// a pointer to a small ID object, and the thrall row inside ThrallInfo).
struct OwnedClass {
    int placeableOwner{-1};
    int followerOwner{-1};
    int followerInfo{-1};
};
// A thrall, pet or mount: an NPC whose BP_ThrallComponent_C names its owner.
struct FollowerCount {
    Handle component;
    std::string kind, type, category;
    Vector3 at{};
    bool read{}, gone{};
};
struct ContainerJob {
    uint32_t id{};
    int64_t ownerId{};
    // Finding the owner's placeables walks the whole object table (about 0.8 s on a small world), so it is
    // sliced like the reads: scanNext is the next object slot, scanTotal the table size when last seen.
    bool scanning{true};
    int scanNext{}, scanTotal{};
    std::unordered_map<uintptr_t, OwnedClass> classes;
    std::string ownerError, followerError;
    std::vector<ContainerCount> containers;
    std::vector<FollowerCount> followers;
    size_t next{}, nextFollower{};
    uint64_t startedMs{}, finishedMs{}, stacks{};
    double workMs{};
    std::string error;
    bool done() const { return finishedMs != 0; }
};
std::string ContainerKind(const std::string &className) {
    auto kind = className;
    if (kind.rfind("BP_PL_", 0) == 0)
        kind = kind.substr(6);
    if (kind.size() > 2 && kind.compare(kind.size() - 2, 2, "_C") == 0)
        kind.resize(kind.size() - 2);
    return kind;
}
OwnedClass OwnedClassOf(uintptr_t object, uintptr_t klass, std::string &followerError) {
    OwnedClass entry;
    if (ClassChainHas(klass, "PlaceableBase")) {
        try {
            StableIdMember(object, "OwnerStableId");
            entry.placeableOwner = Member(object, "OwnerStableId").offset;
        } catch (...) {
        }
        return entry;
    }
    if (!ClassChainHas(klass, "BP_ThrallComponent_C"))
        return entry;
    try {
        auto field = Member(object, "OwnerUniqueID");
        if (field.type == "ObjectProperty" && field.size == 8 && field.arrayDim == 1)
            entry.followerOwner = field.offset;
        else if (followerError.empty())
            followerError = "OwnerUniqueID is a " + field.type;
    } catch (const std::exception &e) {
        if (followerError.empty())
            followerError = std::string("OwnerUniqueID: ") + e.what();
    }
    try {
        auto info = Member(object, "ThrallInfo");
        if (info.type == "StructProperty")
            for (auto &field : Fields(Get<uintptr_t>(info.address + 0x70)))
                if (field.type == "NameProperty" && field.size == 8) {
                    entry.followerInfo = info.offset + field.offset;
                    break;
                }
    } catch (...) {
    }
    return entry;
}
// A thrall's owner: OwnerUniqueID points at a small ID object whose 64-bit integer is the clan or character ID.
// The integer's offset is found once per ID class.
std::unordered_map<uintptr_t, int> followerIdOffsets;
int64_t FollowerOwnerId(uintptr_t component, int pointerOffset, std::string &error) {
    uintptr_t id{};
    if (!Read(component + pointerOffset, &id, sizeof(id)) || !id)
        return 0;
    uintptr_t klass{};
    if (!Read(id + 0x10, &klass, sizeof(klass)) || !klass)
        return 0;
    auto known = followerIdOffsets.find(klass);
    if (known == followerIdOffsets.end()) {
        int offset = -1;
        std::string layout;
        try {
            for (auto k = klass; k && offset < 0; k = Get<uintptr_t>(k + 0x40))
                for (auto &field : Fields(k)) {
                    layout += field.name + ":" + field.type + "@" + std::to_string(field.offset) + " ";
                    if ((field.type == "Int64Property" || field.type == "UInt64Property") && field.size == 8) {
                        offset = field.offset;
                        break;
                    }
                }
        } catch (...) {
        }
        if (offset < 0 && error.empty())
            error = "no 64-bit ID in " + ObjectName(klass) + ": " + layout;
        known = followerIdOffsets.emplace(klass, offset).first;
    }
    int64_t owner{};
    if (known->second < 0 || !Read(id + known->second, &owner, sizeof(owner)))
        return 0;
    return owner;
}
std::string FollowerCategory(const std::string &kind) {
    auto lower = Lower(kind);
    if (lower.find("mount") != std::string::npos)
        return "Mount";
    if (lower.find("humanoid") != std::string::npos || lower.find("thrall") != std::string::npos ||
        lower.find("golem") != std::string::npos || lower.find("companion") != std::string::npos)
        return "Thrall";
    return "Pet";
}
constexpr int containerScanSlice = 2048;
void ScanContainerSlice(ContainerJob &job) {
    auto end = job.scanNext + containerScanSlice;
    job.scanTotal = SnapshotRange(job.scanNext, end, [&](uintptr_t object, uintptr_t klass, uint32_t flags,
                                                         Handle handle) {
        if (flags & (0x10 | 0x20))
            return;
        auto known = job.classes.find(klass);
        if (known == job.classes.end())
            known = job.classes.emplace(klass, OwnedClassOf(object, klass, job.followerError)).first;
        auto &entry = known->second;
        if (entry.placeableOwner >= 0) {
            int64_t owner{};
            if (!Read(object + entry.placeableOwner, &owner, sizeof(owner)) || owner != job.ownerId)
                return;
            ContainerCount container;
            container.placeable = handle;
            container.kind = ContainerKind(ObjectName(klass));
            job.containers.push_back(std::move(container));
        } else if (entry.followerOwner >= 0) {
            if (FollowerOwnerId(object, entry.followerOwner, job.followerError) != job.ownerId)
                return;
            FollowerCount follower;
            follower.component = handle;
            if (entry.followerInfo >= 0) {
                RawName row{};
                if (Read(object + entry.followerInfo, &row, sizeof(row)) && row.index)
                    follower.type = NameString(row);
            }
            job.followers.push_back(std::move(follower));
        }
    });
    job.scanNext = end;
    if (job.scanNext >= job.scanTotal) {
        job.scanning = false;
        job.classes.clear();
    }
}
// Places a follower: its NPC (the component's outer), class and location.
void ReadFollower(FollowerCount &follower) {
    try {
        auto component = Resolve(follower.component);
        auto actor = Get<uintptr_t>(component + 0x20);
        Ref(actor, true);
        follower.kind = ContainerKind(ObjectName(Get<uintptr_t>(actor + 0x10)));
        if (follower.kind.rfind("BP_", 0) == 0)
            follower.kind = follower.kind.substr(3);
        follower.category = FollowerCategory(follower.kind + " " + follower.type);
        try {
            follower.at = Location(actor);
        } catch (...) {
        }
        follower.read = true;
    } catch (...) {
        follower.gone = true;
    }
}
std::deque<ContainerJob> containerJobs;
uint32_t nextContainerJob = 0;
constexpr double containerTickBudgetMs = 4.0;
double MillisecondsSince(LARGE_INTEGER start) {
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return 1000.0 * static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);
}
// The item inventories a placeable holds, by the member that points at each.
std::vector<std::pair<std::string, uintptr_t>> PlaceableInventories(uintptr_t placeable) {
    auto inventoryClass = Class("ItemInventory");
    std::vector<std::pair<std::string, uintptr_t>> found;
    std::set<uintptr_t> seen, classes;
    for (auto k = Get<uintptr_t>(placeable + 0x10); k && classes.size() < 64 && classes.insert(k).second;
         k = Get<uintptr_t>(k + 0x40))
        for (auto &p : Fields(k)) {
            if (p.type != "ObjectProperty" || p.size != 8 || p.arrayDim != 1)
                continue;
            auto value = Get<uintptr_t>(placeable + p.offset);
            if (!value || !seen.insert(value).second)
                continue;
            try {
                Ref(value, true);
                if (ClassIs(Get<uintptr_t>(value + 0x10), inventoryClass))
                    found.push_back({p.name, value});
            } catch (...) {
            }
        }
    return found;
}
int PlaceableTemplateId(uintptr_t placeable) {
    for (auto name : {"PlaceableTemplateId", "TemplateId", "TemplateID", "m_TemplateId"})
        try {
            auto field = Member(placeable, name);
            if (field.type == "IntProperty" && field.size == 4)
                return Get<int>(placeable + field.offset);
        } catch (...) {
        }
    return 0;
}
void ReadContainer(ContainerCount &container, uint64_t &stacks) {
    uintptr_t placeable{};
    try {
        placeable = Resolve(container.placeable);
    } catch (...) {
        container.gone = true;
        return;
    }
    try {
        container.at = Location(placeable);
    } catch (...) {
    }
    container.name = ObjectName(placeable);
    container.templateId = PlaceableTemplateId(placeable);
    for (auto &[compartment, inventory] : PlaceableInventories(placeable)) {
        int size = 0;
        try {
            size = InventorySize(inventory);
        } catch (...) {
            continue;
        }
        for (int slot = 0; slot < size; ++slot) {
            auto item = InventoryItem(inventory, slot);
            if (!item)
                continue;
            container.items.push_back(
                {{"templateId", BaseTemplate(item)}, {"count", IntStat(item, 1)}, {"compartment", compartment}});
            ++stacks;
        }
    }
}
void ContainerJobsTick() {
    LARGE_INTEGER start{};
    QueryPerformanceCounter(&start);
    for (auto &job : containerJobs) {
        if (job.done())
            continue;
        while (job.scanning && MillisecondsSince(start) < containerTickBudgetMs)
            ScanContainerSlice(job);
        while (!job.scanning && job.next < job.containers.size() &&
               MillisecondsSince(start) < containerTickBudgetMs) {
            auto &container = job.containers[job.next++];
            try {
                ReadContainer(container, job.stacks);
                container.read = true;
            } catch (const std::exception &e) {
                container.gone = true;
                if (job.error.empty())
                    job.error = e.what();
            }
        }
        while (!job.scanning && job.next >= job.containers.size() && job.nextFollower < job.followers.size() &&
               MillisecondsSince(start) < containerTickBudgetMs)
            ReadFollower(job.followers[job.nextFollower++]);
        job.workMs += MillisecondsSince(start);
        if (!job.scanning && job.next >= job.containers.size() && job.nextFollower >= job.followers.size())
            job.finishedMs = GetTickCount64();
        return; // one job's slice a tick
    }
}
Json ContainerJobJson(const ContainerJob &job, bool detail) {
    std::map<int, std::pair<int64_t, int>> totals; // template -> count, stacks
    int gone = 0;
    Json containers = Json::array();
    for (auto &container : job.containers) {
        if (container.gone)
            ++gone;
        for (auto &item : container.items) {
            auto &total = totals[item["templateId"].get<int>()];
            total.first += item["count"].get<int>();
            ++total.second;
        }
        if (detail && container.read && !container.gone)
            containers.push_back({{"name", container.name},
                                  {"kind", container.kind},
                                  {"templateId", container.templateId},
                                  {"location", {std::lround(container.at.x), std::lround(container.at.y),
                                                std::lround(container.at.z)}},
                                  {"items", container.items}});
    }
    Json list = Json::array();
    for (auto &[templateId, total] : totals)
        list.push_back({{"templateId", templateId}, {"count", total.first}, {"stacks", total.second}});
    Json answer = {{"job", job.id},
                   {"ownerId", std::to_string(job.ownerId)},
                   {"done", job.done()},
                   {"containers", job.containers.size()},
                   {"read", job.next},
                   {"gone", gone},
                   {"stacks", job.stacks},
                   {"workMs", std::lround(job.workMs)},
                   {"scanning", job.scanning},
                   {"scanned", job.scanTotal ? std::min(1.0, double(job.scanNext) / job.scanTotal) : 0.0},
                   {"totals", list}};
    if (detail)
        answer["list"] = containers;
    Json followers = Json::array();
    for (auto &follower : job.followers)
        if (follower.read)
            followers.push_back({{"kind", follower.kind},
                                 {"type", follower.type},
                                 {"category", follower.category},
                                 {"location", {std::lround(follower.at.x), std::lround(follower.at.y),
                                               std::lround(follower.at.z)}}});
    answer["followers"] = followers;
    if (job.error.empty() && job.containers.empty() && !job.ownerError.empty())
        answer["firstError"] = "couldn't read placeable owners: " + job.ownerError;
    if (!job.error.empty())
        answer["firstError"] = job.error;
    if (!job.followerError.empty())
        answer["followerError"] = job.followerError;
    return answer;
}
std::string ContainerJobText(const ContainerJob &job) {
    auto data = ContainerJobJson(job, false);
    if (job.scanning)
        return "Finding the containers of " + std::to_string(job.ownerId) + " (job " + std::to_string(job.id) +
               "): " + std::to_string(job.containers.size()) + " so far. Ask again with: cpsi containers result " +
               std::to_string(job.id);
    if (!job.done())
        return "Counting the containers of " + std::to_string(job.ownerId) + " (job " + std::to_string(job.id) +
               "): " + std::to_string(job.next) + " of " + std::to_string(job.containers.size()) +
               " read. Ask again with: cpsi containers result " + std::to_string(job.id);
    if (job.containers.empty() && job.followers.empty())
        return "Owner " + std::to_string(job.ownerId) + " has no placeables in the world" +
               (job.error.empty() ? std::string(".") : " (" + job.error + ").");
    auto totals = data["totals"];
    std::vector<Json> sorted(totals.begin(), totals.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const Json &a, const Json &b) { return a["count"].get<int64_t>() > b["count"].get<int64_t>(); });
    std::string text = "Owner " + std::to_string(job.ownerId) + ": " + std::to_string(job.containers.size()) +
                       " containers, " + std::to_string(job.stacks) + " stacks, " + std::to_string(sorted.size()) +
                       " item types, " + std::to_string(job.followers.size()) + " followers (job " +
                       std::to_string(job.id) + ")";
    for (size_t i = 0; i < sorted.size() && i < 25; ++i)
        text += "\ntemplate " + std::to_string(sorted[i]["templateId"].get<int>()) + " x" +
                std::to_string(sorted[i]["count"].get<int64_t>()) + " in " +
                std::to_string(sorted[i]["stacks"].get<int>()) + " stacks";
    if (sorted.size() > 25)
        text += "\n... " + std::to_string(sorted.size() - 25) + " more (cpsi json containers result " +
                std::to_string(job.id) + " has them all, with each container)";
    return text;
}
std::string CmdContainers(const std::vector<std::string> &words) {
    Need(words, 2, "containers <clan or character id>  |  containers result <job> [list]");
    if (Lower(words[1]) == "result") {
        Need(words, 3, "containers result <job> [list]");
        auto id = static_cast<uint32_t>(PositiveInt(words[2], "job", INT32_MAX));
        // Totals and followers by default; "list" adds every container with its items, which for a big clan is
        // thousands of stacks, so it is only sent when asked for.
        bool list = words.size() > 3 && Lower(words[3]) == "list";
        for (auto &job : containerJobs)
            if (job.id == id) {
                if (cpsiData)
                    *cpsiData = ContainerJobJson(job, list);
                return ContainerJobText(job);
            }
        Fail("no job " + words[2] + " (only the last 8 are kept)");
    }
    char *end{};
    auto ownerId = strtoll(words[1].c_str(), &end, 10);
    if (words[1].empty() || *end || ownerId < 1)
        Fail("the owner must be a clan ID or a character ID");
    for (auto &job : containerJobs)
        if (job.ownerId == ownerId && !job.done()) {
            if (cpsiData)
                *cpsiData = ContainerJobJson(job, false);
            return ContainerJobText(job);
        }
    ContainerJob job;
    job.id = ++nextContainerJob;
    job.ownerId = ownerId;
    job.startedMs = GetTickCount64();
    containerJobs.push_back(std::move(job));
    while (containerJobs.size() > 8)
        containerJobs.pop_front();
    auto &added = containerJobs.back();
    if (cpsiData)
        *cpsiData = ContainerJobJson(added, false);
    return "Counting the containers of " + std::to_string(ownerId) + " (job " + std::to_string(added.id) +
           "). Ask for it with: cpsi containers result " + std::to_string(added.id);
}
// Does the player know a feat or recipe? Read-only.
std::string CmdKnows(const std::vector<std::string> &words) {
    Need(words, 4, "knows <player> feat|recipe <id>");
    auto player = FindPlayer(words[1]);
    auto kind = Lower(words[2]);
    if (kind != "feat" && kind != "recipe")
        Fail("say feat or recipe");
    auto id = PositiveInt(words[3], "id", INT32_MAX);
    auto known = kind == "feat" ? FeatKnown(Progression(player.character), id)
                                : RecipeKnown(RecipeBook(player.character), id);
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"kind", kind}, {"id", id}, {"known", known}};
    return Who(player) + (known ? " knows " : " does not know ") + kind + " " + std::to_string(id) + ".";
}
void ApplyAppearance(uintptr_t item, int appearance);
// Sets the look of one backpack item (armor or weapon) to another item's, through the game's own visual check.
std::string CmdSetTransmog(const std::vector<std::string> &words) {
    Need(words, 4, "settransmog <player> <backpack slot> <appearance template id>");
    auto player = FindPlayer(words[1]);
    auto slot = std::stoi(words[2]);
    if (slot < 0 || slot > 1000)
        Fail("slot out of range");
    auto appearance = PositiveInt(words[3], "appearance template id", INT32_MAX);
    if (!fullIntSetter)
        Fail("the appearance setter is unavailable on this build");
    auto inventory = CharacterInventory(player.character, "backpack");
    if (slot >= InventorySize(inventory))
        Fail("slot out of range");
    auto item = InventoryItem(inventory, slot);
    if (!item)
        Fail("backpack slot " + std::to_string(slot) + " is empty");
    auto before = IntStat(item, 70);
    ApplyAppearance(item, appearance);
    return "Set the look of " + Who(player) + "'s backpack slot " + std::to_string(slot) + " (template " +
           std::to_string(BaseTemplate(item)) + ") from " + std::to_string(before) + " to " + std::to_string(appearance) +
           ".";
}
// ---------- live edits (Edits group, plus freeze in PlayerHelp) ----------
// A clan's in-memory Guild object, found by its database ID (m_GuildStableId = guilds.guildId). The game keeps
// every clan loaded, so offline clans are found too.
uintptr_t FindGuild(int64_t clanId) {
    auto guildClass = Class("Guild");
    std::vector<uintptr_t> candidates;
    std::map<uintptr_t, bool> isGuild;
    Snapshot([&](uintptr_t object, uintptr_t klass, uint32_t flags, Handle) {
        if (flags & (0x10 | 0x20))
            return;
        auto known = isGuild.find(klass);
        if (known == isGuild.end())
            known = isGuild.emplace(klass, ClassIs(klass, guildClass)).first;
        if (known->second)
            candidates.push_back(object);
    });
    std::vector<uintptr_t> found;
    for (auto guild : candidates)
        try {
            Ref(guild, true);
            if (StableIdMember(guild, "m_GuildStableId") == clanId)
                found.push_back(guild);
        } catch (...) {
        }
    if (found.empty())
        Fail("no clan " + std::to_string(clanId) + " is loaded in the game");
    if (found.size() > 1)
        Fail("more than one clan object has ID " + std::to_string(clanId) + "; not changed");
    return found[0];
}
int64_t ClanId(const std::string &text) {
    char *end{};
    auto value = strtoll(text.c_str(), &end, 10);
    if (text.empty() || *end || value < 1)
        Fail("the clan ID must be a positive whole number");
    return value;
}
// The rest of the words from `from`, as one name: printable, no quotes, 1 to `longest` characters.
std::string NameFrom(const std::vector<std::string> &words, size_t from, size_t longest) {
    std::string name;
    for (size_t i = from; i < words.size(); ++i)
        name += (i == from ? "" : " ") + words[i];
    auto wide = WideText(name);
    auto length = wide.size() - 1; // WideText ends with a terminator
    if (length == 0 || length > longest)
        Fail("the name must be 1 to " + std::to_string(longest) + " characters");
    for (size_t i = 0; i < length; ++i)
        if (auto c = wide[i]; c < 32 || c == L'"' || c == 127)
            Fail("the name has a character that isn't allowed");
    return name;
}
// Replaces a reflected FString member with a copy made by the game's own FString, freeing the old text with
// the game's FMemory::Free, so the game can later grow or free it as its own.
void SetStringMember(uintptr_t object, const std::string &member, const std::string &value) {
    auto field = Member(object, member);
    if (field.type != "StrProperty" || field.size != 16 || field.arrayDim != 1)
        Fail("member_is_not_string:" + member);
    if (!rcon.makeString || !rcon.gameFree)
        Fail("game_string_functions_unavailable");
    auto wide = WideText(value);
    alignas(16) unsigned char built[16]{};
    rcon.makeString(built, wide.data());
    auto address = reinterpret_cast<unsigned char *>(object + field.offset);
    unsigned char old[16];
    memcpy(old, address, 16);
    memcpy(address, built, 16);
    if (auto oldData = *reinterpret_cast<void **>(old))
        rcon.gameFree(oldData);
}
// Asks the game to save a character soon, as the game's own forced rename does after it renames someone
// (ServerForcedRenameCharacter_Implementation calls the character's ActorPersistenceComponent at vtable+0x510 with
// true and 5.0, reaching the component through the pointer the character caches at +0x1658, m_ActorPersistence).
// Without it a rename waits for the periodic save, and a relog before then loads the old name. Returns false when
// anything about the layout differs from build 27518758, without calling anything.
// Returns an empty string when the save was requested, otherwise why not.
std::string SaveCharacterSoon(uintptr_t character) {
    constexpr size_t cachedComponent = 0x1658, requestSave = 0x510;
    try {
        auto field = Member(character, "m_ActorPersistence");
        if (field.offset != cachedComponent) {
            char text[64]{};
            snprintf(text, sizeof(text), "m_ActorPersistence is at 0x%llx", static_cast<unsigned long long>(field.offset));
            return text;
        }
        auto component = PointerMember(character, "m_ActorPersistence");
        if (!component)
            return "no persistence component";
        // The class is in /Script/UE4Dreamworld, which the class table doesn't load: check the chain by name.
        bool persistence = false;
        std::set<uintptr_t> seen;
        for (auto klass = Get<uintptr_t>(component + 0x10); klass && seen.size() < 64 && seen.insert(klass).second;
             klass = Get<uintptr_t>(klass + 0x40))
            if (ObjectName(klass) == "ActorPersistenceComponent" &&
                ObjectName(Get<uintptr_t>(klass + 0x20)) == "/Script/UE4Dreamworld") {
                persistence = true;
                break;
            }
        if (!persistence)
            return "the component isn't an ActorPersistenceComponent";
        using RequestSave = void (*)(uintptr_t, bool, float);
        auto call = Get<RequestSave>(Get<uintptr_t>(component) + requestSave);
        call(component, true, 5.0f);
        return {};
    } catch (const std::exception &error) {
        return error.what();
    } catch (...) {
        return "unknown failure";
    }
}
// Characters renamed by renamecharacter since the server started. A game client writes the sender name into its own
// chat lines (ChatRpcData.userName), using the name it was given at join, and the server passes it on as sent; so a
// player renamed live keeps the old name in chat until they relog. Their chat lines get the name the server holds.
// Keyed by character object: if the address is reused, the line still gets that character's own server name.
// Game thread only.
std::set<uintptr_t> renamedCharacters;
void UseServerChatName(uintptr_t controller, uintptr_t parameters) {
    constexpr size_t userName = 72; // checked by ValidateChatLayout
    auto character = PointerMember(controller, "Character");
    if (!character || !renamedCharacters.count(character))
        return;
    auto name = CharacterName(character);
    if (name.empty() || !rcon.makeString || !rcon.gameFree)
        return;
    auto field = reinterpret_cast<unsigned char *>(parameters + userName);
    uintptr_t data{};
    int32_t count{};
    memcpy(&data, field, 8);
    memcpy(&count, field + 8, 4);
    if (data && count > 1 && count <= 256) {
        std::wstring sent(static_cast<size_t>(count - 1), L'\0');
        if (Read(data, sent.data(), sent.size() * sizeof(wchar_t)) && Utf8(sent) == name)
            return;
    }
    auto wide = WideText(name);
    alignas(16) unsigned char built[16]{};
    rcon.makeString(built, wide.data());
    memcpy(field, built, 16);
    if (data)
        rcon.gameFree(reinterpret_cast<void *>(data));
}
// A renamed player's own game keeps the old name in places (their own chat lines) until they rejoin, so after a
// rename they get a message box and are kicked a few seconds later, after the game has saved the new name. The
// kick goes through the game's own KickPlayer, as the account rescue's does. The controller is kept as a handle, so
// if the player leaves first nothing else is kicked. Game thread only.
struct RenameKick {
    Handle controller;
    std::string name;
    uint64_t at{};
};
std::deque<RenameKick> renameKicks;
constexpr uint64_t renameKickDelayMs = 8000; // after the 5 s save the rename asks for
void RenameKickTick() {
    auto now = GetTickCount64();
    while (!renameKicks.empty() && now >= renameKicks.front().at) {
        auto pending = std::move(renameKicks.front());
        renameKicks.pop_front();
        try {
            auto controller = Resolve(pending.controller);
            uintptr_t gameSession = 0;
            ValidatedBattlEyeInstance(&gameSession);
            if (!sessionKickSlot)
                Fail("kick_slot_unknown");
            auto kick = reinterpret_cast<KickPlayerFn>(Get<uintptr_t>(Get<uintptr_t>(gameSession) + sessionKickSlot));
            if (!InExecutableSection(reinterpret_cast<uintptr_t>(kick), true))
                Fail("kick_outside_code");
            OwnedText reason("Your character was renamed to " + pending.name + ". Please rejoin.");
            kick(reinterpret_cast<void *>(gameSession), reinterpret_cast<void *>(controller), reason.bytes.data());
            LogRuntime("Rename kick done: " + pending.name);
        } catch (const std::exception &e) {
            LogRuntime("Rename kick dropped (" + pending.name + "): " + e.what());
        }
    }
}
std::string CmdRenameCharacter(const std::vector<std::string> &words) {
    Need(words, 3, "renamecharacter <player> <new name>");
    auto player = FindPlayer(words[1]);
    auto name = NameFrom(words, 2, 32);
    auto before = Who(player);
    {
        OwnedText text(name);
        Value argument("TextProperty", 0, 16, {}, std::vector<unsigned char>(text.bytes.begin(), text.bytes.end()));
        Invoke(player.character, "SetCharacterName", {{"Name", argument}}, "", 0);
        text.kept = true;
    }
    auto after = CharacterName(player.character);
    if (after != name)
        Fail("the game still calls them '" + after + "'");
    renamedCharacters.insert(player.character);
    auto why = SaveCharacterSoon(player.character);
    auto saving = why.empty();
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)},
                     {"name", after},
                     {"saved", saving ? "soon" : "periodic"}};
    // Their own game shows the new name everywhere only after they rejoin: tell them, then kick.
    std::string kicked;
    try {
        if (renameKicks.size() >= 64)
            Fail("too_many_pending_kicks");
        if (!sessionKickSlot)
            Fail("the game's kick isn't available");
        SendMessageBox(player.controller, "Character renamed",
                       "An admin renamed your character to " + after +
                           ".\n\nYou will be disconnected in a few seconds. Please rejoin to see your new name "
                           "everywhere.");
        renameKicks.push_back({Ref(player.controller), after, GetTickCount64() + renameKickDelayMs});
        kicked = " They were told and are kicked in " + std::to_string(renameKickDelayMs / 1000) +
                 " seconds, so their game shows the new name when they rejoin.";
    } catch (const std::exception &e) {
        kicked = std::string(" They weren't kicked (") + e.what() +
                 "); their own chat shows the old name until they rejoin.";
    }
    return "Renamed " + before + " to " + after +
           (saving ? ". The game saves it in about 5 seconds."
                   : ". The game saves it at its next periodic save (" + why + ").") +
           kicked;
}
std::string CmdRenameClan(const std::vector<std::string> &words) {
    Need(words, 3, "renameclan <clan id> <new name>");
    auto clanId = ClanId(words[1]);
    auto name = NameFrom(words, 2, 64);
    auto guild = FindGuild(clanId);
    auto before = StringMember(guild, "m_GuildName");
    SetStringMember(guild, "m_GuildName", name);
    auto after = StringMember(guild, "m_GuildName");
    if (after != name)
        Fail("the clan is still called '" + after + "'");
    if (cpsiData)
        *cpsiData = {{"clanId", std::to_string(clanId)}, {"name", after}, {"before", before}};
    // The game saves a clan's name only when its own rename path runs, so this change lives in memory until the
    // restart unless the database row (guilds.name) is updated too; Conan RCON Admin does both.
    return "Renamed clan " + std::to_string(clanId) + " from '" + before + "' to '" + after +
           "' in the running game. The game doesn't save it: update guilds.name too, or it reverts at the next restart.";
}
std::string CmdClanLeader(const std::vector<std::string> &words) {
    Need(words, 3, "clanleader <clan id> <player>");
    auto clanId = ClanId(words[1]);
    auto player = FindPlayer(words[2]);
    auto guild = FindGuild(clanId);
    auto theirs = Return<uintptr_t>(Invoke(player.character, "GetGuild", {}, "ObjectProperty", 8));
    if (theirs != guild)
        Fail(Who(player) + " isn't in clan " + std::to_string(clanId));
    if (StableIdMember(guild, "m_GuildMasterPlayerId") == player.characterId)
        return Who(player) + " already leads clan " + std::to_string(clanId) + ".";
    Invoke(guild, "PromoteToGuildMaster", {{"NewGuildMaster", Object(player.character)}}, "", 0);
    auto leader = StableIdMember(guild, "m_GuildMasterPlayerId");
    if (leader != player.characterId)
        Fail("the game kept leader " + std::to_string(leader));
    if (cpsiData)
        *cpsiData = {{"clanId", std::to_string(clanId)}, {"leader", std::to_string(leader)}};
    return Who(player) + " now leads clan " + std::to_string(clanId) + ".";
}
std::string CmdSetLevel(const std::vector<std::string> &words) {
    Need(words, 3, "setlevel <player> <level>");
    auto player = FindPlayer(words[1]);
    auto level = PositiveInt(words[2], "level", 300);
    Invoke(Progression(player.character), "SetLevel", {{"NewLevel", Int(level)}}, "", 0);
    return "Asked the game to set " + Who(player) + " to level " + std::to_string(level) +
           "; the database has it at the next save.";
}
uintptr_t MovementOf(uintptr_t character) {
    auto movement = PointerMember(character, "CharacterMovement");
    if (!movement)
        Fail("no movement component");
    RequireClass(movement, "CharacterMovementComponent");
    return movement;
}
int MovementMode(uintptr_t movement) {
    auto field = Member(movement, "MovementMode");
    if (field.size != 1 || (field.type != "ByteProperty" && field.type != "EnumProperty"))
        Fail("movement_mode_schema_mismatch");
    return Get<uint8_t>(movement + field.offset);
}
std::string CmdFreeze(const std::vector<std::string> &words, bool freeze) {
    Need(words, 2, freeze ? "freeze <player>" : "unfreeze <player>");
    auto player = FindPlayer(words[1]);
    auto movement = MovementOf(player.character);
    Invoke(movement, freeze ? "DisableMovement" : "SetDefaultMovementMode", {}, "", 0);
    auto mode = MovementMode(movement);
    if (cpsiData)
        *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"frozen", mode == 0}};
    if (freeze != (mode == 0))
        Fail("the game has their movement mode at " + std::to_string(mode));
    return (freeze ? "Froze " : "Unfroze ") + Who(player) + ".";
}
#include "Economy.inl"
const char *cpsiHelp = "cpsi commands:\n"
                       "status | players | events | inventory <player> [backpack|equipment|hotbar|all] | "
                       "quests <player> | journeys <player> | knows <player> feat|recipe <id> | "
                       "containers <clan or character id> (then containers result <job>): its containers' items and its "
                       "thralls, pets and mounts | character <player>\n"
                       "json <command> ...: the same command, answered as one JSON object (for admin tools)\n"
                       "PlayerHelp: teleport <player> <x> <y> <z|ground> | teleport <player> <to player> | "
                       "message <player|all> <text> | popup <player> <text> | kill <player> | freeze <player> | "
                       "unfreeze <player>\n"
                       "QuestFixes: questadvance <player> <quest> <task> [times] | questnpcs <player> | "
                       "journeystep <player> <journey> | journeycomplete <player> <journey>\n"
                       "Items: giveitem <player> <template id> [count] | learnfeat <player> <id> | "
                       "learnrecipe <player> <id> | settransmog <player> <backpack slot> <appearance id>\n"
                       "Edits: renamecharacter <player> <new name> | setlevel <player> <level> | "
                       "renameclan <clan id> <new name> | clanleader <clan id> <player>\n"
                       "Economy: shop [list] | shop add <key> <item id> <quantity> <price> <name> | "
                       "shop set <key> name|item|quantity|price|onsale <value> | shop remove <key> | "
                       "economy | economy set <setting> <value> | economy give <player> <amount> | "
                       "economy balance <player> | economy history [player] | economy wipe confirm\n"
                       "<player> is a character ID or a name, typed as it is (spaces included). Groups are turned on "
                       "in the [RconCommands] section of ConanPublicServerImprovements.ini.";
// Runs one cpsi command line (without the leading "cpsi"). Changes are logged. `failed` is set when the command
// was unknown, off or refused.
std::string RunCpsiText(const std::string &line, bool &failed) {
    auto words = SplitWords(line);
    auto command = words.empty() ? std::string("status") : Lower(words[0]);
    struct Entry {
        const char *name;
        const std::atomic<bool> *group; // null: read-only, always on
        const char *groupName;
    };
    static const Entry table[] = {{"status", nullptr, ""},
                                  {"help", nullptr, ""},
                                  {"players", nullptr, ""},
                                  {"inventory", nullptr, ""},
                                  {"quests", nullptr, ""},
                                  {"journeys", nullptr, ""},
                                  {"events", nullptr, ""},
                                  {"knows", nullptr, ""},
                                  {"containers", nullptr, ""},
                                  {"character", nullptr, ""},
                                  {"shop", nullptr, ""}, // changes check the Economy group themselves
                                  {"economy", nullptr, ""},
                                  {"settransmog", &rconItemsOn, "Items"},
                                  {"teleport", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"message", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"popup", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"kill", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"questadvance", &rconQuestFixesOn, "QuestFixes"},
                                  {"questnpcs", &rconQuestFixesOn, "QuestFixes"},
                                  {"journeystep", &rconQuestFixesOn, "QuestFixes"},
                                  {"journeycomplete", &rconQuestFixesOn, "QuestFixes"},
                                  {"giveitem", &rconItemsOn, "Items"},
                                  {"learnfeat", &rconItemsOn, "Items"},
                                  {"learnrecipe", &rconItemsOn, "Items"},
                                  {"freeze", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"unfreeze", &rconPlayerHelpOn, "PlayerHelp"},
                                  {"renamecharacter", &rconEditsOn, "Edits"},
                                  {"setlevel", &rconEditsOn, "Edits"},
                                  {"renameclan", &rconEditsOn, "Edits"},
                                  {"clanleader", &rconEditsOn, "Edits"}};
    const Entry *entry = nullptr;
    for (auto &candidate : table)
        if (command == candidate.name)
            entry = &candidate;
    failed = true;
    if (!entry)
        return "Unknown cpsi command '" + command + "'.\n" + cpsiHelp;
    if (entry->group && !entry->group->load())
        return "cpsi " + command + " is off. Set " + entry->groupName +
               "=true in the [RconCommands] section of ConanPublicServerImprovements.ini to allow it.";
    std::string reply;
    failed = false;
    try {
        if (command == "clanleader")
            JoinPlayerName(words, 2);
        else if (command == "economy" && words.size() > 2 && Lower(words[1]) != "set")
            JoinPlayerName(words, 2);
        else if (command != "renameclan" && command != "shop" && command != "economy")
            JoinPlayerName(words, 1);
        if (command == "teleport" && words.size() != 5)
            JoinPlayerName(words, 2);
        if (command == "status")
            reply = CpsiStatus();
        else if (command == "help")
            reply = cpsiHelp;
        else if (command == "players")
            reply = CmdPlayers();
        else if (command == "inventory")
            reply = CmdInventory(words);
        else if (command == "quests")
            reply = CmdQuests(words);
        else if (command == "journeys")
            reply = CmdJourneys(words);
        else if (command == "events")
            reply = CmdEvents();
        else if (command == "knows")
            reply = CmdKnows(words);
        else if (command == "containers")
            reply = CmdContainers(words);
        else if (command == "character")
            reply = CmdCharacter(words);
        else if (command == "settransmog")
            reply = CmdSetTransmog(words);
        else if (command == "teleport")
            reply = CmdTeleport(words);
        else if (command == "message" || command == "popup")
            reply = CmdMessage(words, command == "popup");
        else if (command == "kill")
            reply = CmdKill(words);
        else if (command == "questadvance")
            reply = CmdQuestAdvance(words);
        else if (command == "questnpcs")
            reply = CmdQuestNpcs(words);
        else if (command == "journeystep" || command == "journeycomplete")
            reply = CmdJourneyComplete(words, command == "journeycomplete");
        else if (command == "giveitem")
            reply = CmdGiveItem(words);
        else if (command == "learnfeat" || command == "learnrecipe")
            reply = CmdLearn(words, command == "learnfeat");
        else if (command == "freeze" || command == "unfreeze")
            reply = CmdFreeze(words, command == "freeze");
        else if (command == "renamecharacter")
            reply = CmdRenameCharacter(words);
        else if (command == "setlevel")
            reply = CmdSetLevel(words);
        else if (command == "renameclan")
            reply = CmdRenameClan(words);
        else if (command == "clanleader")
            reply = CmdClanLeader(words);
        else if (command == "shop")
            reply = CmdShop(words);
        else if (command == "economy")
            reply = CmdEconomy(words);
    } catch (const std::exception &e) {
        reply = "cpsi " + command + " failed: " + e.what();
        failed = true;
    }
    if (entry->group)
        LogRuntime("RCON: cpsi " + line + " -> " + (failed ? reply : reply.substr(0, reply.find('\n'))));
    return reply;
}
// `cpsi json <command> ...` answers with one JSON object for admin tools: {"ok", "text", "data"?}. "text" is the
// reply the plain command gives; "data" is the structured form for status, players, inventory, quests and journeys.
std::map<std::string, std::vector<std::string>> cpsiParts; // game thread only (RCON handlers run there)
std::string RunCpsi(const std::string &line) {
    auto words = SplitWords(line);
    if (words.empty() || Lower(words[0]) != "json") {
        bool failed = false;
        return RunCpsiText(line, failed);
    }
    if (words.size() == 4 && Lower(words[1]) == "part") {
        auto found = cpsiParts.find(words[2]);
        int index = -1;
        try {
            index = std::stoi(words[3]);
        } catch (...) {
        }
        if (found == cpsiParts.end() || index < 0 || index >= static_cast<int>(found->second.size()))
            return R"({"ok":false,"text":"no such part; ask again"})";
        return Json{{"ok", true}, {"id", words[2]}, {"parts", found->second.size()}, {"part", index},
                    {"chunk", found->second[static_cast<size_t>(index)]}}
            .dump();
    }
    auto rest = line.substr(std::min(line.size(), Lower(line).find("json") + 4));
    while (!rest.empty() && rest[0] == ' ')
        rest.erase(0, 1);
    Json data = Json::object();
    bool failed = false;
    std::string text;
    cpsiData = &data;
    try {
        text = RunCpsiText(rest, failed);
    } catch (...) {
        failed = true;
        text = "cpsi failed";
    }
    cpsiData = nullptr;
    Json answer = {{"ok", !failed}, {"text", text}};
    if (!failed && !data.empty())
        answer["data"] = data;
    // RCON replies are ASCII (anything else arrives as '?') and long ones are cut short, so the JSON is
    // ASCII-escaped and a long answer is handed out in parts: {"parts", "id", "chunk"} for part 0, then
    // `cpsi json part <id> <n>` for each later part. The parts joined are the JSON answer.
    auto whole = answer.dump(-1, ' ', true, Json::error_handler_t::replace);
    constexpr size_t partSize = 6000;
    if (whole.size() <= partSize)
        return whole;
    static uint32_t nextId = 0;
    auto id = std::to_string(++nextId);
    std::vector<std::string> parts;
    for (size_t at = 0; at < whole.size(); at += partSize)
        parts.push_back(whole.substr(at, partSize));
    cpsiParts[id] = parts;
    while (cpsiParts.size() > 8)
        cpsiParts.erase(cpsiParts.begin());
    return Json{{"ok", !failed}, {"id", id}, {"parts", parts.size()}, {"part", 0}, {"chunk", parts[0]}}.dump();
}
// Called by the RCON plugin, on the game thread (checked: game-thread-only commands refuse otherwise). Nothing may
// throw out.
bool CpsiCommand(uintptr_t, const unsigned char *args, unsigned char *reply) {
    std::wstring answer;
    try {
        ++rconCalls;
        if (GetCurrentThreadId() != gameThreadId && rconCallsOffGameThread++ == 0)
            LogRuntime("RCON: cpsi ran off the game thread (tid " + std::to_string(GetCurrentThreadId()) + ")");
        // The plugin passes the words after the command; join them so quotes and message text survive.
        std::string line;
        if (args) {
            auto data = Get<uintptr_t>(reinterpret_cast<uintptr_t>(args));
            auto count = Get<int32_t>(reinterpret_cast<uintptr_t>(args) + 8);
            for (int32_t i = 0; data && i < count && i < 64; ++i)
                try {
                    line += (line.empty() ? "" : " ") + Utf8(ReadFStringAt(data + 16 * static_cast<uintptr_t>(i)));
                } catch (...) {
                }
        }
        if (Lower(line.substr(0, 5)) == "cpsi " || Lower(line) == "cpsi")
            line = line.size() > 5 ? line.substr(5) : std::string();
        std::string text;
        if (!rconCommandsOff)
            text = RunCpsi(line);
        else if (Lower(line.substr(0, 4)) == "json")
            text = R"({"ok":false,"off":true,"text":"cpsi commands are turned off ([RconCommands] Enabled=false)."})";
        else
            text = "cpsi commands are turned off ([RconCommands] Enabled=false).";
        auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
        answer.resize(static_cast<size_t>(size));
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), answer.data(), size);
    } catch (...) {
        answer = L"cpsi failed";
    }
    try {
        // The reply must be the game's own allocation: build it with the game's FString, then swap it in.
        alignas(16) unsigned char built[16]{};
        rcon.makeString(built, answer.c_str());
        unsigned char old[16];
        memcpy(old, reply, 16);
        memcpy(reply, built, 16);
        auto oldData = *reinterpret_cast<void **>(old);
        if (oldData)
            rcon.gameFree(oldData);
    } catch (...) {
        return false;
    }
    return true;
}
// Game thread, once the world is up (so the game has run its own registrations and loaded the RCON plugin).
void RconCommandsTick() {
    if (rconRegistered || !rconArmed)
        return;
    auto now = GetTickCount64();
    static uint64_t nextLookMs = 0;
    if (now < nextLookMs)
        return;
    nextLookMs = now + 1000;
    try {
        ValidatedBattlEyeInstance();
    } catch (...) {
        return; // no world yet
    }
    rconRegistered = true; // one attempt
    try {
        alignas(16) unsigned char pluginName[16]{}, commandName[16]{}, usage[16]{}, handler[32]{}, result[32]{};
        auto plugin = *reinterpret_cast<uint64_t *>(rcon.makeNameAnsi(pluginName, "RconPlugin"));
        auto manager = rcon.moduleManager();
        auto module = manager ? rcon.loadModule(manager, plugin) : 0;
        if (!module)
            Fail("rcon_plugin_not_loaded");
        auto registerCommand = Get<uintptr_t>(Get<uintptr_t>(module) + rcon.registerSlot);
        DWORD64 base{};
        auto entry = RtlLookupFunctionEntry(registerCommand, &base, nullptr);
        if (!entry || base != engine.imageBase || base + entry->BeginAddress != registerCommand)
            Fail("rcon_register_not_a_function");
        auto name = *reinterpret_cast<uint64_t *>(rcon.makeName(commandName, L"cpsi"));
        rcon.makeString(usage, L"Usage: cpsi help");
        rcon.makeDelegate(handler, reinterpret_cast<const void *>(&CpsiCommand));
        reinterpret_cast<RegisterCommandFn>(registerCommand)(module, result, name, usage, handler);
        // The plugin keeps its own copies; the temporaries are left as they are (a few bytes, once).
        LogRuntime("RCON command registered: cpsi (cpsi help lists the commands)");
    } catch (const std::exception &e) {
        LogRuntime(std::string("RCON commands unavailable: ") + e.what());
    }
}
// ---- Player chat commands (!help, !transmog, !opencaches) ----
// Read from the chat RPC the server receives (ServerSendChatMessage, whose layout ValidateChatLayout checked), queued,
// and run on the game thread just after, from Drain. The reply is a private chat line. Unknown !words are left alone.

// The game's protected int-stat setter. Appearance (ItemIntStat 70) is in the item's restricted-stat set, so the
// reflected SetIntStat refuses it; the setter that skips that check is found by structure and checked: it reads the
// same restricted-count global as the ordinary setter, tail-calls the same storage setter, and its restriction list
// holds 70. Anything else and transmog stays off.
uintptr_t TailJump(uintptr_t function, const std::vector<unsigned char> &code) {
    uintptr_t target{};
    for (size_t offset = 0; offset + 16 < code.size();) {
        hde64s instruction{};
        auto size = hde64_disasm(code.data() + offset, &instruction);
        if (!size || (instruction.flags & F_ERROR) || offset + size > code.size() - 16)
            Fail("native_instruction_decode_failed");
        if (instruction.opcode == 0xe9) {
            if (target)
                Fail("multiple_native_tail_jumps");
            target = function + offset + size + static_cast<int32_t>(instruction.imm.imm32);
        }
        offset += size;
    }
    if (!target)
        Fail("native_tail_jump_missing");
    return target;
}
void DiscoverAuthoritySetter() {
    auto fn = FindFunction(Class("GameItem"), "SetIntStat");
    auto thunk = Get<uintptr_t>(fn.address + 0xd8);
    auto thunkCode = FunctionCode(thunk);
    auto cdo = Default("GameItem");
    auto vtable = Get<uintptr_t>(cdo);
    std::set<uintptr_t> ordinary;
    for (size_t offset = 0; offset + 16 < thunkCode.size();) {
        hde64s instruction{};
        auto size = hde64_disasm(thunkCode.data() + offset, &instruction);
        if (!size || (instruction.flags & F_ERROR) || offset + size > thunkCode.size() - 16)
            Fail("setter_thunk_decode_failed");
        if (instruction.opcode == 0xff && instruction.modrm_mod == 2 && instruction.modrm_reg == 2 &&
            instruction.modrm_rm == 0) {
            auto slot = instruction.disp.disp32;
            if (slot < 2048 && !(slot & 7)) {
                auto target = Get<uintptr_t>(vtable + slot);
                std::array<unsigned char, 4> prefix{};
                if (Read(target, prefix.data(), prefix.size()) &&
                    prefix == std::array<unsigned char, 4>{0x40, 0x53, 0x8b, 0x05})
                    ordinary.insert(target);
            }
        }
        offset += size;
    }
    if (ordinary.size() != 1)
        Fail("ordinary_item_setter_not_uniquely_resolved");
    auto normal = *ordinary.begin();
    auto normalCode = FunctionCode(normal);
    int32_t displacement{};
    memcpy(&displacement, normalCode.data() + 4, 4);
    auto restrictedCount = normal + 8 + displacement;
    auto storageSetter = TailJump(normal, normalCode);
    if (Get<int>(restrictedCount) != 1)
        Fail("restricted_stat_set_size_changed");
    const std::vector<unsigned char> signature = {0x40, 0x53, 0x80, 0x7c, 0x24, 0x30, 0,
                                                  0x45, 0x8b, 0xd8, 0x48, 0x8b, 0xd9, 0x75};
    std::set<uintptr_t> candidates;
    for (auto section : engine.sections) {
        if (!section.executable)
            continue;
        std::vector<unsigned char> code(section.size);
        if (!Read(section.address, code.data(), code.size()))
            continue;
        auto start = code.begin();
        for (;;) {
            auto found = std::search(start, code.end(), signature.begin(), signature.end());
            if (found == code.end())
                break;
            auto function = section.address + static_cast<uintptr_t>(found - code.begin());
            start = found + 1;
            std::vector<unsigned char> body;
            try {
                body = FunctionCode(function);
            } catch (...) {
                continue;
            }
            if (body.size() < 40 || body[15] != 0x8b || body[16] != 0x05)
                continue;
            int32_t relative{};
            memcpy(&relative, body.data() + 17, 4);
            if (function + 21 + relative != restrictedCount || TailJump(function, body) != storageSetter)
                continue;
            bool restrictedAppearance = false;
            for (size_t i = 0; i + 7 < body.size() - 16; ++i) {
                if (body[i] != 0x4c || body[i + 1] != 0x8b || body[i + 2] != 0x05)
                    continue;
                memcpy(&relative, body.data() + i + 3, 4);
                auto data = Get<uintptr_t>(function + i + 7 + relative);
                if (data && Get<int>(data) == 70)
                    restrictedAppearance = true;
            }
            if (restrictedAppearance)
                candidates.insert(function);
        }
    }
    if (candidates.size() != 1)
        Fail("authority_setter_not_uniquely_validated");
    fullIntSetter = reinterpret_cast<FullIntSetter>(*candidates.begin());
}
std::map<std::string, int> StatEnum(uintptr_t item, const std::string &function) {
    auto fn = FindFunction(Get<uintptr_t>(item + 0x10), function);
    for (auto &property : fn.parameters)
        if (property.name == "statID") {
            auto values = Enumerators(property);
            if (values.empty())
                Fail("stat_enum_not_found");
            return values;
        }
    Fail("stat_parameter_not_found");
}
bool Sentinel(const std::string &name) {
    return name.find("MAX") != std::string::npos || name == "Max" || name == "Count" || name == "Invalid";
}
// Every int and float stat but appearance, plus the base template: what must not change when the look does.
std::map<std::string, double> StatsBesidesAppearance(uintptr_t item) {
    std::map<std::string, double> stats;
    for (auto &entry : StatEnum(item, "GetIntStat"))
        if (!Sentinel(entry.first) && entry.second != 70)
            stats["i:" + entry.first] = IntStat(item, entry.second);
    for (auto &entry : StatEnum(item, "GetFloatStat"))
        if (!Sentinel(entry.first))
            stats["f:" + entry.first] = FloatStat(item, entry.second);
    stats["template"] = BaseTemplate(item);
    return stats;
}
// Sets an item's appearance through the protected setter after the game accepts the look for that slot; if any
// other stat changes or the look didn't take, the old appearance is put back.
void ApplyAppearance(uintptr_t item, int appearance) {
    if (!fullIntSetter)
        Fail("appearance_setter_unavailable");
    if (appearance <= 0)
        Fail("appearance_must_be_positive_template_id");
    if (!Return<uint8_t>(Invoke(item, "CanBeVisualItem", {{"TemplateId", Int(appearance)}}, "BoolProperty", 1)))
        Fail("game_rejected_visual_template");
    if (IntStat(item, 0) != 1 || IntStat(item, 1) != 1)
        Fail("transmog_requires_single_nonstackable_item");
    auto sourceStat = [&](int id) {
        return Return<int>(Invoke(Default("GameItemSpawner"), "GetGameItemDefaultIntStatValue",
                                  {{"TemplateId", Int(appearance)}, {"statID", Byte(id)}}, "IntProperty", 4));
    };
    auto location = IntStat(item, 17), weapon = IntStat(item, 23);
    if ((!location && !weapon) || sourceStat(0) != 1 || sourceStat(17) != location || sourceStat(23) != weapon)
        Fail("incompatible_appearance_equipment_slot_or_weapon_type");
    auto before = StatsBesidesAppearance(item);
    auto oldLook = IntStat(item, 70);
    std::string problem;
    try {
        fullIntSetter(reinterpret_cast<void *>(item), 70, appearance, true, true);
        if (StatsBesidesAppearance(item) != before)
            problem = "nonappearance_state_changed";
        else if (IntStat(item, 70) != appearance ||
                 Return<int>(Invoke(item, "GetVisualItemTemplateId", {}, "IntProperty", 4)) != appearance)
            problem = "visual_getter_did_not_accept_appearance";
    } catch (const std::exception &error) {
        problem = error.what();
    }
    if (!problem.empty()) {
        try {
            Ref(item, true);
            fullIntSetter(reinterpret_cast<void *>(item), 70, oldLook, true, true);
        } catch (...) {
        }
        Fail("transmog_failed_restored:" + problem);
    }
}
int TemplateDefault(int templateId, int stat) {
    return Return<int>(Invoke(Default("GameItemSpawner"), "GetGameItemDefaultIntStatValue",
                              {{"TemplateId", Int(templateId)}, {"statID", Byte(stat)}}, "IntProperty", 4));
}
void SetDye(uintptr_t item, int stat, int value) {
    Invoke(item, "SetIntStat", {{"statID", Byte(stat)}, {"Value", Int(value)}, {"Replicate", Bool(true)}}, "", 0);
    if (IntStat(item, stat) != value && fullIntSetter)
        fullIntSetter(reinterpret_cast<void *>(item), stat, value, true, true);
    if (IntStat(item, stat) != value)
        Fail("dye_not_applied:stat=" + std::to_string(stat));
}
// !transmog: each equipped armor piece's look (appearance 70 and dyes 42-45) is copied onto every backpack copy of
// the same item that still has all five at its template's defaults. Armor is EQUIP_LOCATION 3 head .. 7 feet;
// `only` (3-7) limits it to one slot. Returns the reply.
std::string CopyLooks(uintptr_t character, int only, const char *slotName) {
    static const char *names[] = {"", "", "", "helm", "chest", "gloves", "leggings", "boots"};
    auto equipment = CharacterInventory(character, "equipment");
    auto backpack = CharacterInventory(character, "backpack");
    int pieces = 0, withLook = 0, failed = 0;
    std::map<int, int> changed;
    auto equipped = InventorySize(equipment);
    for (int slot = 0; slot < equipped; ++slot) {
        auto piece = InventoryItem(equipment, slot);
        if (!piece)
            continue;
        auto location = IntStat(piece, 17);
        if (location < 3 || location > 7 || IntStat(piece, 23) != 0 || (only && location != only))
            continue;
        ++pieces;
        auto base = BaseTemplate(piece);
        auto look = IntStat(piece, 70);
        int dyes[4], defaults[4];
        bool dyed = false;
        for (int i = 0; i < 4; ++i) {
            dyes[i] = IntStat(piece, 42 + i);
            defaults[i] = TemplateDefault(base, 42 + i);
            dyed = dyed || dyes[i] != defaults[i];
        }
        auto defaultLook = TemplateDefault(base, 70);
        bool transmogged = look != defaultLook;
        if (!transmogged && !dyed)
            continue;
        ++withLook;
        auto carried = InventorySize(backpack);
        for (int at = 0; at < carried; ++at) {
            auto item = InventoryItem(backpack, at);
            if (!item || BaseTemplate(item) != base || IntStat(item, 0) != 1 || IntStat(item, 1) != 1)
                continue;
            bool untouched = IntStat(item, 70) == defaultLook;
            for (int i = 0; i < 4 && untouched; ++i)
                untouched = IntStat(item, 42 + i) == defaults[i];
            if (!untouched)
                continue;
            try {
                if (transmogged)
                    ApplyAppearance(item, look);
                for (int i = 0; i < 4; ++i)
                    if (dyes[i] != defaults[i])
                        SetDye(item, 42 + i, dyes[i]);
                ++changed[location];
            } catch (const std::exception &e) {
                ++failed;
                LogRuntime(std::string("!transmog: a piece could not be changed: ") + e.what());
            }
        }
    }
    if (!pieces)
        return only ? std::string("You aren't wearing a ") + slotName + " piece." : "You aren't wearing any armor.";
    if (!withLook)
        return "What you're wearing has no transmog or dye to copy.";
    std::vector<std::string> parts;
    for (auto &[location, count] : changed)
        parts.push_back(std::to_string(count) + " " + names[location]);
    if (parts.empty())
        return failed ? std::to_string(failed) + (failed == 1 ? " piece" : " pieces") +
                            " couldn't be changed; nothing else was."
                      : "Nothing to change: carry untransmogged, undyed copies of what you're wearing in your backpack.";
    std::string list = parts[0];
    for (size_t i = 1; i < parts.size(); ++i)
        list += (i + 1 == parts.size() ? " and " : ", ") + parts[i];
    return "Matched " + list + " in your backpack to what you're wearing." +
           (failed ? " " + std::to_string(failed) + " couldn't be changed." : std::string());
}

// !opencaches. What an Ophidian Magi's Cache gives, read from BPGameItemMekReward_T1's OnUseItem: five fixed rolls
// (inclusive ranges), a Sorcerous Spell Page on a 1-100 roll of 10 or less, and on a coin flip one of Sorcerous
// Reagents, Cloth Pouch or Leather Pouch.
struct CacheItem {
    int templateId;
    const char *name;
    int stackSize;
};
const CacheItem cacheItems[] = {{11053, "Goldstone", 1000},          {11052, "Silverstone", 1000},
                                {11070, "Alchemical Base", 500},     {14173, "Steelfire", 500},
                                {14182, "Demon Blood", 200},         {11131, "Sorcerous Spell Page", 20},
                                {11150, "Sorcerous Reagents", 15},   {11151, "Cloth Pouch", 10},
                                {11152, "Leather Pouch", 5}};
const int cacheFixed[][3] = {{11053, 6, 9}, {11052, 6, 10}, {11070, 12, 20}, {14173, 10, 20}, {14182, 1, 4}};
constexpr int cacheBonus[] = {11150, 11151, 11152};
constexpr int spellPage = 11131;
using Loot = std::map<int, int>;
// Running totals after each cache: element i is the loot of the first i + 1 caches.
std::vector<Loot> RollCachePrefixes(int caches) {
    static std::mt19937 random{std::random_device{}()};
    auto roll = [](int low, int high) { return std::uniform_int_distribution<int>(low, high)(random); };
    std::vector<Loot> prefixes;
    prefixes.reserve(static_cast<size_t>(caches));
    Loot totals;
    for (int i = 0; i < caches; ++i) {
        for (auto &fixed : cacheFixed)
            totals[fixed[0]] += roll(fixed[1], fixed[2]);
        if (roll(1, 100) <= 10)
            ++totals[spellPage];
        if (roll(0, 1) == 1)
            ++totals[cacheBonus[roll(0, 2)]];
        prefixes.push_back(totals);
    }
    return prefixes;
}
// Slots the loot needs if none of it joins a stack already in the backpack (never an underestimate).
int CacheSlotsNeeded(const Loot &loot) {
    int slots = 0;
    for (auto &item : cacheItems) {
        auto found = loot.find(item.templateId);
        if (found != loot.end())
            slots += (found->second + item.stackSize - 1) / item.stackSize;
    }
    return slots;
}
// AddItemTemplate adds at most one stack per call, so each amount is added until it is all there.
int AddUntil(uintptr_t inventory, int templateId, int quantity) {
    auto start = TemplateCount(inventory, templateId);
    int delivered = 0;
    for (int calls = 0; delivered < quantity && calls < 100000; ++calls) {
        Invoke(inventory, "AddItemTemplate",
               {{"TemplateId", Int(templateId)},
                {"Index", Int(-1)},
                {"Context", None()},
                {"quantity", Int(quantity - delivered)},
                {"loot", Bool(false)},
                {"durabilityPercentage", Float(1.0f)},
                {"durability", Float(-1.0f)}},
               "IntProperty", 4);
        auto now = TemplateCount(inventory, templateId) - start;
        if (now <= delivered)
            break;
        delivered = now;
    }
    return delivered;
}
// Occupied slots and capacity of an inventory of any size (Mek-Kamoses' dialogue can push a backpack far past its
// limit). Occupied is the engine's own count: capacity minus GetFreeSpaceCount, negative when over-full.
std::pair<int, int> SlotUse(uintptr_t inventory) {
    auto max = Member(inventory, "MaxItemCount");
    if (max.type != "IntProperty" || max.size != 4)
        Fail("inventory_capacity_schema_mismatch");
    auto capacity = Get<int>(inventory + max.offset);
    auto free = Return<int>(Invoke(inventory, "GetFreeSpaceCount", {}, "IntProperty", 4));
    if (capacity < 0 || capacity > 100000 || capacity - free < 0 || capacity - free > 1000000)
        Fail("inventory_capacity_out_of_range");
    return {capacity - free, capacity};
}
std::string OpenCaches(uintptr_t character) {
    constexpr int cache = 11180;
    auto inventory = CharacterInventory(character, "backpack");
    auto held = TemplateCount(inventory, cache);
    if (held <= 0)
        return "You have no Ophidian Magi's Caches in your backpack.";
    auto [used, capacity] = SlotUse(inventory);
    // The backpack may never end fuller than its capacity, or than it already is when it is over capacity.
    auto ceiling = std::max(capacity, used);
    auto prefixes = RollCachePrefixes(held);
    int count = 0;
    for (int n = held; n > 0; --n)
        if (used - n + CacheSlotsNeeded(prefixes[static_cast<size_t>(n) - 1]) <= ceiling) {
            count = n;
            break;
        }
    if (!count)
        return "Your backpack is too full to open any Ophidian Magi's Caches; make some room first.";
    const auto &loot = prefixes[static_cast<size_t>(count) - 1];
    // Remove the caches, check the room again, then add the loot; if it no longer fits, the caches go back.
    Invoke(inventory, "ValidatedDeleteItemsByTemplate",
           {{"TemplateId", Int(cache)}, {"Context", None()}, {"quantity", Int(count)}}, "BoolProperty", 1);
    auto removed = held - TemplateCount(inventory, cache);
    if (removed <= 0)
        return "Your caches couldn't be opened right now; nothing was changed.";
    auto putBack = [&](int amount) { return AddUntil(inventory, cache, amount) == amount; };
    if (removed != count) {
        if (!putBack(removed))
            LogRuntime("!opencaches: could not put back " + std::to_string(removed) + " caches after a partial removal");
        return "Your caches couldn't be opened right now; nothing was changed.";
    }
    int needed = 0;
    for (auto &[id, amount] : loot)
        if (amount > 0) {
            auto slots = Return<int>(Invoke(inventory, "GetSpaceNeededForItems",
                                            {{"TemplateId", Int(id)}, {"count", Int(amount)}}, "IntProperty", 4));
            if (slots < 0)
                Fail("unknown_loot_template:" + std::to_string(id));
            needed += slots;
        }
    if (needed > ceiling - SlotUse(inventory).first) {
        if (!putBack(count)) {
            LogRuntime("!opencaches: could not put back " + std::to_string(count) + " caches; check this player");
            return "Opening your caches went wrong; ask an admin to check your backpack.";
        }
        return "Your backpack is too full to open your Ophidian Magi's Caches; make some room first.";
    }
    std::string got;
    bool complete = true;
    for (auto &item : cacheItems) {
        auto found = loot.find(item.templateId);
        if (found == loot.end() || found->second <= 0)
            continue;
        auto delivered = AddUntil(inventory, item.templateId, found->second);
        complete = complete && delivered == found->second;
        got += (got.empty() ? "" : ", ") + std::to_string(delivered) + " " + item.name;
    }
    LogRuntime("!opencaches: opened " + std::to_string(count) + " caches: " + got + (complete ? "" : " (INCOMPLETE)"));
    auto left = held - count;
    std::string reply = "Opened " + std::to_string(count) + " Ophidian Magi's Cache" + (count == 1 ? "" : "s") + ": " +
                        got + ".";
    if (!complete)
        reply += " Not all the loot arrived; ask an admin.";
    else if (left > 0)
        reply += " " + std::to_string(left) + " left: make room in your backpack and type !opencaches again.";
    return reply;
}

// Settings ([ChatCommands]) and the queue.
struct PendingChatCommand {
    Handle controller;
    std::string command, line; // line: the command with its words, for the economy
};
std::deque<PendingChatCommand> chatCommandQueue;      // game thread only
std::map<std::pair<int64_t, std::string>, uint64_t> chatCommandLast; // (character, command group) -> last run
struct ChatCommandInfo {
    const char *name;
    int location; // transmog: EQUIP_LOCATION, 0 every slot
    const std::atomic<bool> *on;
    uint64_t cooldownMs;
};
const ChatCommandInfo chatCommandTable[] = {
    {"help", 0, &chatHelpOn, 2000},           {"transmog", 0, &chatTransmogOn, 5000},
    {"transmog-helm", 3, &chatTransmogOn, 5000}, {"transmog-chest", 4, &chatTransmogOn, 5000},
    {"transmog-gloves", 5, &chatTransmogOn, 5000}, {"transmog-leggings", 6, &chatTransmogOn, 5000},
    {"transmog-boots", 7, &chatTransmogOn, 5000}, {"opencaches", 0, &chatOpenCachesOn, 10000},
    {"shop", 0, &economyOn, 1000}, {"buy", 0, &economyOn, 1000},
    {"balance", 0, &economyOn, 1000}, {"pay", 0, &economyOn, 1000}};
const ChatCommandInfo *ChatCommand(const std::string &message, std::string &line) {
    auto text = message;
    while (!text.empty() && isspace(static_cast<unsigned char>(text.back())))
        text.pop_back();
    size_t start = 0;
    while (start < text.size() && isspace(static_cast<unsigned char>(text[start])))
        ++start;
    if (start >= text.size() || text[start] != '!')
        return nullptr;
    line = text.substr(start + 1);
    auto name = Lower(line);
    if (auto word = name.substr(0, name.find(' ')); IsEconomyChat(word)) // these take words after them
        name = word;
    for (auto &entry : chatCommandTable)
        if (name == entry.name && entry.on->load())
            return &entry;
    return nullptr;
}
std::string ChatHelp() {
    std::string text = "Commands:";
    if (chatTransmogOn)
        text += " !transmog copies the transmog and dyes of the armor you wear onto untouched copies in your backpack "
                "(or one slot: !transmog-helm, -chest, -gloves, -leggings, -boots).";
    if (chatOpenCachesOn)
        text += " !opencaches opens the Ophidian Magi's Caches in your backpack.";
    text += EconomyHelp();
    return text;
}
// EventHook, game thread: true when the chat message is one of our commands and must not be shown.
bool SeeChatCommand(uintptr_t controller, uintptr_t frame) {
    if (Get<uint8_t>(frame + 120)) // generated by the game, not typed
        return false;
    std::string line;
    auto command = ChatCommand(ReadFString(frame + 104), line);
    if (!command)
        return false;
    if (chatCommandQueue.size() < 64)
        chatCommandQueue.push_back({Ref(controller), command->name, Lower(line)});
    return !chatShowCommands;
}
// Drain, game thread: runs queued commands after the chat RPC has returned.
void ChatCommandsTick() {
    while (!chatCommandQueue.empty()) {
        auto pending = chatCommandQueue.front();
        chatCommandQueue.pop_front();
        uintptr_t controller = 0;
        std::string who = "?";
        try {
            controller = Resolve(pending.controller);
            RequireClass(controller, "ConanPlayerController");
            const ChatCommandInfo *command = nullptr;
            for (auto &entry : chatCommandTable)
                if (pending.command == entry.name)
                    command = &entry;
            if (!command)
                continue;
            auto character = PointerMember(controller, "Character");
            if (!character || !ClassIs(Get<uintptr_t>(character + 0x10), Class("ConanCharacter"))) {
                SendChat(controller, "Global", "Server", "Spawn your character first, then try again.");
                continue;
            }
            auto id = StableIdMember(character, "CharacterStableId");
            try {
                who = CharacterName(character) + " (" + std::to_string(id) + ")";
            } catch (...) {
                who = std::to_string(id);
            }
            auto now = GetTickCount64();
            auto group = pending.command.rfind("transmog", 0) == 0 ? std::string("transmog") : pending.command;
            auto &last = chatCommandLast[{id, group}];
            if (last && now - last < command->cooldownMs)
                continue; // a repeat within the cooldown is ignored
            last = now;
            std::string reply;
            if (pending.command == "help")
                reply = ChatHelp();
            else if (pending.command == "opencaches")
                reply = OpenCaches(character);
            else if (IsEconomyChat(pending.command))
                reply = EconomyChat(controller, character, id, pending.line);
            else if (!fullIntSetter)
                reply = "!transmog is not available on this server right now.";
            else
                reply = CopyLooks(character, command->location, command->name + 9);
            ++chatCommandsRun;
            if (!reply.empty())
                SendChat(controller, "Global", "Server", reply);
            if (!reply.empty() && pending.command != "help" && pending.command != "shop" && pending.command != "balance")
                LogRuntime("Chat command !" + pending.command + " from " + who + ": " + reply);
        } catch (const std::exception &e) {
            ++chatCommandErrors;
            LogRuntime("Chat command !" + pending.command + " from " + who + " failed: " + e.what());
            try {
                if (controller)
                    SendChat(controller, "Global", "Server", "That command couldn't run right now; nothing was changed.");
            } catch (...) {
            }
        }
    }
}
#include "BatteringRam.inl"
void Drain() {
    if (enabled) {
        if (!chatCommandQueue.empty())
            ChatCommandsTick();
        StartupBuildingCheckTick();
        RconCommandsTick();
        EconomyTick();
        AccountTick();
        BatteringRamTick();
        if (!pendingCorpses.empty())
            ClaimCorpseTick();
        WorldEventsTick();
        if (!renameKicks.empty())
            RenameKickTick();
        if (!containerJobs.empty())
            ContainerJobsTick();
    }
    if (!heldKicks.empty())
        BattlEyeKickTick();
    if (rescueKicksPending)
        AccountRescueTick();
}
void EventHook(void *object, void *function, void *parameters) {
    thread_local int depth = 0;
    if (enabled && !renamedCharacters.empty() && object && function && parameters && chatFunction &&
        reinterpret_cast<uintptr_t>(function) == chatFunction && GetCurrentThreadId() == gameThreadId)
        try {
            UseServerChatName(reinterpret_cast<uintptr_t>(object), reinterpret_cast<uintptr_t>(parameters));
        } catch (const std::exception &e) {
            if (++chatCommandErrors <= 5)
                LogRuntime(std::string("Chat name check failed: ") + e.what());
        }
    if (enabled && chatCommandsOn && function && parameters && chatFunction &&
        reinterpret_cast<uintptr_t>(function) == chatFunction && GetCurrentThreadId() == gameThreadId)
        try {
            if (SeeChatCommand(reinterpret_cast<uintptr_t>(object), reinterpret_cast<uintptr_t>(parameters)))
                return; // a command, kept out of chat ([ChatCommands] ShowCommandsInChat=false)
        } catch (const std::exception &e) {
            if (++chatCommandErrors <= 5)
                LogRuntime(std::string("Chat command check failed: ") + e.what());
        }
    bool blockPurchase = false;
    if (enabled && !magiLimitOff && object && function && parameters && GetCurrentThreadId() == gameThreadId)
        try {
            blockPurchase = IsMagiPurchase(reinterpret_cast<uintptr_t>(function)) &&
                            BlockMagiPurchase(reinterpret_cast<uintptr_t>(object), reinterpret_cast<uintptr_t>(parameters));
        } catch (const std::exception &e) {
            if (++magiLimitErrors <= 5)
                LogRuntime(std::string("Magi cache limit check failed: ") + e.what());
        }
    if (blockPurchase)
        return;
    bool blockPlacement = false;
    if (enabled && !siegeSupportOff && object && function && parameters && GetCurrentThreadId() == gameThreadId)
        try {
            blockPlacement = IsPlacePlaceable(reinterpret_cast<uintptr_t>(function)) &&
                             BlockSiegeSupport(reinterpret_cast<uintptr_t>(object), reinterpret_cast<uintptr_t>(parameters));
        } catch (const std::exception &e) {
            if (++siegeSupportErrors <= 5)
                LogRuntime(std::string("Siege support check failed: ") + e.what());
        }
    if (blockPlacement)
        return;
    int curse = 0;
    if (enabled && object && function && GetCurrentThreadId() == gameThreadId)
        try {
            curse = CurseEvent(reinterpret_cast<uintptr_t>(function));
            if (curse)
                BeforeCurseEvent(reinterpret_cast<uintptr_t>(object), curse);
        } catch (const std::exception &e) {
            if (++curseErrors <= 5)
                LogRuntime(std::string("Corrupting Curse patch failed: ") + e.what());
        }
    thread_local int buffTickDepth = 0;
    bool skipEvent = false, isBuffTick = false;
    if (enabled && object && function && GetCurrentThreadId() == gameThreadId)
        try {
            isBuffTick = buffTickName &&
                         *reinterpret_cast<const uint32_t *>(reinterpret_cast<uintptr_t>(function) + 0x18) == buffTickName;
            if (buffTickDepth > 0 && !curseFixOff && IsCurseOnHit(reinterpret_cast<uintptr_t>(function))) {
                skipEvent = true;
                ++curseSelfRefreshBlocked;
            }
        } catch (const std::exception &e) {
            if (++curseErrors <= 5)
                LogRuntime(std::string("Corrupting Curse tick check failed: ") + e.what());
        }
    auto safeTick = function && GetCurrentThreadId() == gameThreadId &&
                    *reinterpret_cast<const uint32_t *>(reinterpret_cast<uintptr_t>(function) + 0x18) ==
                        receiveTickName;
    ++depth;
    if (isBuffTick)
        ++buffTickDepth;
    if (!skipEvent)
        originalEvent(object, function, parameters);
    if (isBuffTick)
        --buffTickDepth;
    --depth;
    if (curse)
        try {
            AfterCurseEvent(reinterpret_cast<uintptr_t>(object), curse);
        } catch (const std::exception &e) {
            if (++curseErrors <= 5)
                LogRuntime(std::string("Corrupting Curse measurement failed: ") + e.what());
        }
    if (!depth && safeTick && *reinterpret_cast<const volatile DWORD *>(gameThreadIdAddress) == gameThreadId) {
        ++depth;
        Drain();
        --depth;
    }
}

DWORD OldestThread() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        Fail("thread_snapshot_failed");
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    DWORD selected{};
    uint64_t earliest = UINT64_MAX;
    if (Thread32First(snapshot, &entry))
        do {
            if (entry.th32OwnerProcessID != GetCurrentProcessId())
                continue;
            HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (!thread)
                continue;
            FILETIME created{}, exited{}, kernel{}, user{};
            if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
                uint64_t time = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
                if (time < earliest) {
                    earliest = time;
                    selected = entry.th32ThreadID;
                }
            }
            CloseHandle(thread);
        } while (Thread32Next(snapshot, &entry));
    CloseHandle(snapshot);
    if (!selected)
        Fail("main_thread_not_identified");
    return selected;
}
void DiscoverGameThread() {
    auto main = OldestThread();
    auto imported =
        reinterpret_cast<uintptr_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentThreadId"));
    std::set<uintptr_t> matches;
    for (auto section : engine.sections) {
        if (!section.executable)
            continue;
        std::vector<unsigned char> code(section.size);
        if (!Read(section.address, code.data(), code.size()))
            continue;
        for (size_t i = 0; i + 12 <= code.size(); ++i) {
            if (code[i] != 0xff || code[i + 1] != 0x15 || code[i + 6] != 0x3b || code[i + 7] != 0x05)
                continue;
            int32_t displacement{}, compare{};
            memcpy(&displacement, code.data() + i + 2, 4);
            memcpy(&compare, code.data() + i + 8, 4);
            if (Get<uintptr_t>(section.address + i + 6 + displacement) != imported)
                continue;
            auto global = section.address + i + 12 + compare;
            if (Get<DWORD>(global) != main)
                continue;
            int initializers = 0;
            for (size_t j = 0; j + 13 <= code.size(); ++j) {
                if (code[j] != 0xc6 || code[j + 1] != 0x05 || code[j + 6] != 1 || code[j + 7] != 0x89 ||
                    code[j + 8] != 0x05)
                    continue;
                int32_t write{};
                memcpy(&write, code.data() + j + 9, 4);
                if (section.address + j + 13 + write == global)
                    ++initializers;
            }
            if (initializers >= 2)
                matches.insert(global);
        }
    }
    if (matches.size() != 1)
        Fail("game_thread_global_not_uniquely_validated");
    gameThreadIdAddress = *matches.begin();
    gameThreadId = main;
    LogRuntime("Game-thread identity validated: tid=" + std::to_string(main) +
               " globalRva=" + std::to_string(gameThreadIdAddress - engine.imageBase));
}
} // namespace

// Worker thread, hourly: one line with what each fix did, only when something happened.
void LogHourlySummary() {
    struct Count {
        const char *label;
        std::atomic<uint64_t> &value;
        uint64_t last;
    };
    static Count counts[] = {{"Corrupting Curse clears corrected", cursePatched, 0},
                             {"curse self-refreshes blocked", curseSelfRefreshBlocked, 0},
                             {"BattlEye kicks made safe", battlEyeKicksGuarded, 0},
                             {"BattlEye kicks skipped to avoid a crash", battlEyeKicksSkipped, 0},
                             {"BattlEye kick messages shown", battlEyeKickNotices, 0},
                             {"accounts rescued", accountRescues, 0},
                             {"bodies given the claim time limit", claimCorpseCut, 0},
                             {"siege placements refused", siegePlacementsBlocked, 0},
                             {"battering rams made to wear normally", ramsFixed, 0},
                             {"Magi cache purchases refused", magiPurchasesBlocked, 0},
                             {"world event region fixes", regionRewrites, 0}};
    std::string line;
    for (auto &count : counts) {
        auto now = count.value.load();
        if (now != count.last)
            line += (line.empty() ? "" : ", ") + std::to_string(now - count.last) + " " + count.label;
        count.last = now;
    }
    if (!line.empty())
        LogRuntime("Last hour: " + line);
}
void StartRuntime(const EngineAnchors &anchors, const std::filesystem::path &directory) {
    engine = anchors;
    logDirectory = directory;
    try {
        if (!engine.objects.chunked || engine.objects.stride != 24 || engine.objects.objectOffset != 8)
            Fail("registry_layout_not_approved");
        ReadSettings();
        DiscoverGameThread();
        IndexClasses();
        receiveTickName = Get<uint32_t>(FindFunction(Class("Actor"), "ReceiveTick").address + 0x18);
        try {
            auto buff = Class("BuffMasterComponent");
            auto cleared = Get<uint32_t>(FindFunction(buff, "GameplayEffectToApplyOnBuffCleared").address + 0x18);
            buffStartName = Get<uint32_t>(FindFunction(buff, "GameplayEffectToApplyOnBuffStart").address + 0x18);
            buffClearedName = cleared;
            buffTickName = Get<uint32_t>(FindFunction(buff, "GameplayEffectToApplyOnBuffTick").address + 0x18);
            LogRuntime("Corrupting Curse fix ready");
        } catch (const std::exception &e) {
            buffStartName = 0;
            buffTickName = 0;
            LogRuntime(std::string("Corrupting Curse fix unavailable: ") + e.what());
        }
        try {
            ValidateChatLayout();
        } catch (const std::exception &e) {
            LogRuntime(std::string("Chat notices unavailable (rules still apply): ") + e.what());
        }
        RefreshGameModeCandidates();
        auto status = MH_Initialize();
        if (status != MH_OK)
            Fail("minhook_initialize:" + std::to_string(status));
        status = MH_CreateHook(reinterpret_cast<void *>(engine.processEvent), reinterpret_cast<void *>(&EventHook),
                               reinterpret_cast<void **>(&originalEvent));
        if (status != MH_OK)
            Fail("minhook_create:" + std::to_string(status));
        enabled = true;
        status = MH_EnableHook(reinterpret_cast<void *>(engine.processEvent));
        if (status != MH_OK) {
            enabled = false;
            Fail("minhook_enable:" + std::to_string(status));
        }
        LogRuntime("Runtime active: game-thread scheduler running, original ProcessEvent preserved");
        try {
            ArmClaimCorpseRule();
            if (MH_CreateHook(reinterpret_cast<void *>(registerCorpseCode), reinterpret_cast<void *>(&RegisterCorpseHook),
                              reinterpret_cast<void **>(&originalRegisterCorpse)) != MH_OK ||
                MH_EnableHook(reinterpret_cast<void *>(registerCorpseCode)) != MH_OK) {
                originalRegisterCorpse = nullptr;
                Fail("register_corpse_hook_failed");
            }
            LogRuntime("Claim body rule ready (applies only while Enabled=true)");
        } catch (const std::exception &e) {
            LogRuntime(std::string("Claim body rule unavailable: ") + e.what());
        }
        try {
            ArmBattlEyeKickGuard();
            try {
                RefreshBattlEyeInstance();
            } catch (...) {
            }
            if (MH_CreateHook(reinterpret_cast<void *>(battlEyeKickCode), reinterpret_cast<void *>(&BattlEyeKickHook),
                              reinterpret_cast<void **>(&originalBattlEyeKick)) != MH_OK ||
                MH_EnableHook(reinterpret_cast<void *>(battlEyeKickCode)) != MH_OK) {
                originalBattlEyeKick = nullptr;
                Fail("battleye_kick_hook_failed");
            }
            LogRuntime("BattlEye kick guard ready");
        } catch (const std::exception &e) {
            LogRuntime(std::string("BattlEye kick guard unavailable: ") + e.what());
        }
        try {
            ArmAccountRescue();
            if (MH_CreateHook(reinterpret_cast<void *>(accountDecideCode), reinterpret_cast<void *>(&AccountDecideHook),
                              reinterpret_cast<void **>(&originalAccountDecide)) != MH_OK ||
                MH_EnableHook(reinterpret_cast<void *>(accountDecideCode)) != MH_OK) {
                originalAccountDecide = nullptr;
                Fail("account_decide_hook_failed");
            }
            LogRuntime("Account rescue ready: database " + accountDatabase.string());
        } catch (const std::exception &e) {
            LogRuntime(std::string("Account rescue unavailable: ") + e.what());
        }
        try {
            ArmStartupBuildingCheck();
        } catch (const std::exception &e) {
            LogRuntime(std::string("Startup building check unavailable: ") + e.what());
        }
        try {
            DiscoverAuthoritySetter();
            LogRuntime("Appearance setter ready (for !transmog)");
        } catch (const std::exception &e) {
            LogRuntime(std::string("!transmog unavailable: ") + e.what());
        }
        try {
            ArmRconCommands();
            LogRuntime("RCON commands ready: cpsi registers once the world is up");
        } catch (const std::exception &e) {
            LogRuntime(std::string("RCON commands unavailable: ") + e.what());
        }
        ReadWorldEventsSettings();
        std::thread(EconomyWorker).detach();
        std::thread(BankWorker).detach();
        std::thread([] {
            for (uint64_t tick = 0;; ++tick) {
                Sleep(250);
                if (Disabled(logDirectory))
                    enabled = false;
                if (tick % 20 == 0 || settingsReadRequested.exchange(false))
                    ReadSettings();
                if (!siegeSupportOff && (tick % 120 == 60 || siegeRescanRequested.exchange(false)))
                    try {
                        RefreshSiegeEngines();
                    } catch (...) {
                        ++siegeSupportErrors;
                    }
                if ((originalBattlEyeKick || validateAllBuildings || rconArmed) && tick % 40 == 20)
                    try {
                        RefreshBattlEyeInstance();
                        if (originalBattlEyeKick)
                            ReportBattlEyeGuardReady();
                    } catch (...) {
                    }
                if (tick % 20 == 10)
                    WorldEventsPlanTick();
                if (tick % 14400 == 14399)
                    LogHourlySummary();
                // Revalidate the cached game mode every 10 s; rescan only if no candidate resolves.
                if (tick % 40 == 0) {
                    bool live = false;
                    {
                        std::lock_guard<std::mutex> lock(gameModeMutex);
                        for (auto h : gameModeCandidates)
                            try {
                                Resolve(h);
                                live = true;
                            } catch (...) {
                            }
                    }
                    if (!live)
                        try {
                            RefreshGameModeCandidates();
                        } catch (...) {
                        }
                }
            }
        }).detach();
    } catch (const std::exception &e) {
        enabled = false;
        LogRuntime(std::string("Runtime disabled: ") + e.what());
    }
}
