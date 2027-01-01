// ---- Battering ram wear ----
// Included by Runtime.cpp. Most of a battering ram's wear comes from an event its blueprint binds to its holder's
// controller. The game can miss that binding, and the ram then hardly wears. This looks for a drawn ram without the
// binding and runs the blueprint's own two binding steps for it.
constexpr const char *ramClassName = "BP_Item_BatteringRam_Base_C";
constexpr const char *ramGraphName = "ExecuteUbergraph_BP_Item_BatteringRam_Base";
constexpr int ramTemplate = 50592; // the only item with that blueprint
constexpr uint64_t ramCheckMs = 100; // one player each time
struct RamBinding {
    uintptr_t klass{}, graph{};
    int entry{};
    uint64_t eventName{};
};
RamBinding ramBinding;              // game thread only
std::deque<Handle> ramCheckPlayers; // game thread only: player states still to look at this round

bool IsBatteringRam(uintptr_t item) {
    std::set<uintptr_t> seen;
    for (auto klass = Get<uintptr_t>(item + 0x10); klass && seen.size() < 32 && seen.insert(klass).second;
         klass = Get<uintptr_t>(klass + 0x40))
        if (ObjectName(klass) == ramClassName)
            return true;
    return false;
}
// Where the blueprint's graph binds the event: EX_BindDelegate, EX_AddMulticastDelegate, EX_PopExecutionFlow, reached
// by a jump for player controllers. Anything but exactly one match means the game changed, and nothing is run.
const RamBinding &FindRamBinding(uintptr_t item) {
    auto klass = Get<uintptr_t>(item + 0x10);
    auto graph = FindFunction(klass, ramGraphName);
    if (ramBinding.klass == klass && ramBinding.graph == graph.address)
        return ramBinding;
    if (graph.parameters.size() != 1 || graph.parameters[0].type != "IntProperty" || graph.parameters[0].offset != 0)
        Fail("ram_graph_schema_mismatch");
    auto data = Get<uintptr_t>(graph.address + 0x60); // UStruct::Script
    auto size = Get<int>(graph.address + 0x68), capacity = Get<int>(graph.address + 0x6c);
    if (!data || size < 256 || size > 65536 || capacity < size)
        Fail("ram_graph_code_not_found");
    std::vector<unsigned char> code(static_cast<size_t>(size));
    if (!Read(data, code.data(), code.size()))
        Fail("ram_graph_code_unreadable");
    int entry = -1, matches = 0;
    for (int i = 0; i + 65 <= size; ++i) {
        if (code[i] != 0x61 || code[i + 23] != 0x5c || code[i + 64] != 0x4d)
            continue;
        for (int j = 0; j + 5 <= size; ++j) {
            int32_t target{};
            memcpy(&target, code.data() + j + 1, 4);
            if (code[j] == 0x07 && target == i) { // EX_JumpIfNot
                entry = i;
                ++matches;
                break;
            }
        }
    }
    if (matches != 1)
        Fail("ram_binding_step_not_found:" + std::to_string(matches));
    auto event = FindFunction(klass, "OnInstigatedAnyDamage_Event_0");
    ramBinding = {klass, graph.address, entry, Get<uint64_t>(event.address + 0x18)};
    LogRuntime("Battering ram fix ready: binding step at " + std::to_string(entry));
    return ramBinding;
}
// Whether the controller's OnInstigatedAnyDamage calls this item's event. Each entry is a weak object pointer (object
// index, serial number) and a function name.
bool RamIsBound(uintptr_t controller, uintptr_t item, uint64_t eventName) {
    auto field = Member(controller, "OnInstigatedAnyDamage");
    if (field.type != "MulticastInlineDelegateProperty" || field.size != 16 || field.arrayDim != 1)
        Fail("ram_damage_event_schema_mismatch");
    auto data = Get<uintptr_t>(controller + field.offset);
    auto count = Get<int>(controller + field.offset + 8), capacity = Get<int>(controller + field.offset + 12);
    if (count < 0 || count > 1024 || capacity < count)
        Fail("ram_damage_event_list_invalid");
    auto self = Ref(item, true);
    for (int i = 0; i < count; ++i)
        if (Get<int>(data + i * 16) == self.index && Get<int>(data + i * 16 + 4) == self.serial &&
            Get<uint64_t>(data + i * 16 + 8) == eventName)
            return true;
    return false;
}
void CheckRam(uintptr_t state) {
    auto pawn = PointerMember(state, "PawnPrivate");
    if (!pawn || !ClassIs(Get<uintptr_t>(pawn + 0x10), Class("ConanCharacter")))
        return;
    auto controller = Return<uintptr_t>(Invoke(state, "GetPlayerController", {}, "ObjectProperty", 8));
    if (!controller)
        return;
    Ref(controller, true);
    RequireClass(controller, "ConanPlayerController");
    if (PointerMember(controller, "Pawn") != pawn)
        return;
    // A drawn weapon is in the equipment inventory; putting it away moves it to the hotbar.
    auto equipment = CharacterInventory(pawn, "equipment");
    if (!TemplateCount(equipment, ramTemplate))
        return; // almost everyone: one call instead of a look at 200 slots
    auto slots = InventorySize(equipment);
    for (int slot = 0; slot < slots; ++slot) {
        auto item = InventoryItem(equipment, slot);
        if (!item || !IsBatteringRam(item))
            continue;
        auto &binding = FindRamBinding(item);
        if (RamIsBound(controller, item, binding.eventName))
            continue;
        auto owner = Member(item, "OwnerController");
        if (owner.type != "ObjectProperty" || owner.size != 8 || owner.arrayDim != 1)
            Fail("ram_owner_schema_mismatch");
        *reinterpret_cast<uintptr_t *>(item + owner.offset) = controller; // what OnEquip sets just before binding
        alignas(16) std::array<unsigned char, 16> frame{};
        memcpy(frame.data(), &binding.entry, 4);
        originalEvent(reinterpret_cast<void *>(item), reinterpret_cast<void *>(binding.graph), frame.data());
        if (!RamIsBound(controller, item, binding.eventName))
            Fail("ram_binding_did_not_take");
        ++ramsFixed;
        std::string who;
        try {
            who = CharacterName(pawn) + " (" + std::to_string(StableIdMember(pawn, "CharacterStableId")) + ")";
        } catch (...) {
            who = "a player";
        }
        LogRuntime("Battering ram fix: " + who + " was holding a battering ram without its normal wear; it wears normally again");
    }
}
void BatteringRamTick() {
    static uint64_t nextMs = 0;
    auto now = GetTickCount64();
    if (ramFixOff || now < nextMs)
        return;
    nextMs = now + ramCheckMs;
    try {
        if (ramCheckPlayers.empty()) {
            for (auto state : PlayerStates())
                ramCheckPlayers.push_back(Ref(state, true));
            if (ramCheckPlayers.size() < 10)
                nextMs = now + 1000;
            return;
        }
        auto handle = ramCheckPlayers.front();
        ramCheckPlayers.pop_front();
        uintptr_t state = 0;
        try {
            state = Resolve(handle, true);
            RequireClass(state, "PlayerState");
        } catch (...) {
            return; // they left
        }
        CheckRam(state);
    } catch (const std::exception &e) {
        if (++ramFixErrors <= 5)
            LogRuntime(std::string("Battering ram check failed: ") + e.what());
    }
}
