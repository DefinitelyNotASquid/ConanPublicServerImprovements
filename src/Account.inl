// ---- Account balances ([Economy] Currency=account) ----
// Included by Economy.inl. The balances live in the owner's database, reached through ConanEconomyDatabase.dll. Only
// BankWorker calls that DLL, because a call waits for the database; the game thread hands it work and picks up answers.
//
// Nothing is lost or done twice when the database or the server stops:
// - Every operation has its own ID, and the database refuses to do the same ID again.
// - Payments are saved in our own file first and removed once the database has them.
// - A purchase is taken from the balance, then delivered, then finished. One that can't be delivered, or whose answer
//   never came, is given back. What has to happen next is saved in our file ("settling") until the database agrees.
struct BankCredit {
    std::string op;
    int64_t character{}, amount{};
    std::string kind, detail;
};
struct BankTask {
    std::string kind; // balance, shop, buy, pay, or read (for RCON: no message)
    std::string op;
    int64_t character{}, other{}, amount{};
    std::string name, otherName; // pay: who pays whom
    ShopItem item;               // buy
    int quantity{}, page{};
};
struct BankSettle {
    std::string op;
    int64_t character{};
    std::string action; // finish, refund, wipe, or cancel (a transfer whose answer never came)
    std::string detail;
    BankTask task; // cancel: for the message
};
struct BankResult {
    BankTask task;
    std::string code; // empty: done; funds; down: it didn't happen; for a transfer without an answer, wait,
                      // then down or late (it did go through)
    std::string error;
    int64_t balance{};
};
struct {
    HMODULE module{};
    char *(*call)(const char *, int){};
    void (*free)(char *){};
} bankDll; // BankWorker only
std::atomic<bool> bankUp{false}, bankQueuesLoaded{false};
std::mutex bankMutex; // everything down to bankDetail
std::condition_variable bankWake;
std::deque<BankCredit> bankCredits;
std::deque<BankSettle> bankSettles;
std::deque<BankTask> bankTasks;
std::deque<BankResult> bankResults;
std::string bankDetail = "not connected yet";
std::set<int64_t> bankBusy; // game thread: characters with a purchase or payment on its way
struct KnownBalance {
    int64_t balance{};
    uint64_t atMs{};
};
std::map<int64_t, KnownBalance> bankBalances; // game thread: the last answers

std::string NewOperation() {
    std::random_device random;
    char text[33]{};
    snprintf(text, sizeof(text), "%08x%08x%08x%08x", random(), random(), random(), random());
    return text;
}
void Settle(BankSettle settle) {
    if (settle.action != "cancel") // whether a transfer happened is already certain in the database
        QueueWrite("INSERT OR REPLACE INTO bank_settling(op, character_id, action, detail) VALUES (?1, ?2, ?3, ?4)",
                   {settle.op, settle.character, settle.action, settle.detail});
    std::lock_guard<std::mutex> lock(bankMutex);
    bankSettles.push_back(std::move(settle));
    bankWake.notify_one();
}
void AddTask(BankTask task) {
    std::lock_guard<std::mutex> lock(bankMutex);
    bankTasks.push_back(std::move(task));
    bankWake.notify_one();
}
void AddCredit(int64_t character, int64_t amount, const std::string &kind, const std::string &detail) {
    BankCredit credit{NewOperation(), character, amount, kind, detail};
    QueueWrite("INSERT INTO bank_credits(op, character_id, amount, kind, detail) VALUES (?1, ?2, ?3, ?4, ?5)",
               {credit.op, character, amount, kind, detail});
    std::lock_guard<std::mutex> lock(bankMutex);
    bankCredits.push_back(std::move(credit));
    bankWake.notify_one();
}
// Game thread, from LoadEconomy: what the last run left to do.
void LoadBankQueues(SqliteDb &db) {
    std::deque<BankCredit> credits;
    for (auto &row : db.Rows("SELECT op, character_id, amount, kind, detail FROM bank_credits ORDER BY rowid", {}))
        credits.push_back({row[0], std::stoll(row[1]), std::stoll(row[2]), row[3], row[4]});
    std::deque<BankSettle> settles;
    for (auto &row : db.Rows("SELECT op, character_id, action, detail FROM bank_settling ORDER BY rowid", {}))
        settles.push_back({row[0], std::stoll(row[1]), row[2], row[3], {}});
    std::lock_guard<std::mutex> lock(bankMutex);
    bankCredits = std::move(credits);
    bankSettles = std::move(settles);
    bankQueuesLoaded = true;
}

// ---- BankWorker ----
void SetBank(bool up, const std::string &detail) {
    std::lock_guard<std::mutex> lock(bankMutex);
    if (up != bankUp || (!up && detail != bankDetail))
        LogRuntime("Economy database: " + detail);
    bankUp = up;
    bankDetail = detail;
}
void LoadBankDll() {
    if (bankDll.module)
        return;
    auto module = LoadLibraryExW(BankDllPath().c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        Fail("ConanEconomyDatabase.dll couldn't be loaded (Windows error " + std::to_string(GetLastError()) + ")");
    auto version = reinterpret_cast<int (*)()>(GetProcAddress(module, "ConanEconomyApiVersion"));
    auto call = reinterpret_cast<decltype(bankDll.call)>(GetProcAddress(module, "ConanEconomyCall"));
    auto free = reinterpret_cast<decltype(bankDll.free)>(GetProcAddress(module, "ConanEconomyFree"));
    if (!version || !call || !free || version() != 1)
        Fail("ConanEconomyDatabase.dll is from a different version; use the one released with this winmm.dll");
    bankDll.call = call;
    bankDll.free = free;
    bankDll.module = module;
}
Json CallBank(const Json &request) {
    auto text = request.dump(-1, ' ', false, Json::error_handler_t::replace);
    auto reply = bankDll.call(text.c_str(), static_cast<int>(text.size()));
    if (!reply)
        return {{"ok", false}, {"code", "down"}, {"error", "no reply"}};
    std::string copy = reply;
    bankDll.free(reply);
    return Json::parse(copy);
}
bool Worked(const Json &reply) {
    return reply.value("ok", false);
}
// True when the database itself failed, so it isn't known whether the request was done.
bool IsDown(const Json &reply) {
    auto code = reply.value("code", "");
    return !Worked(reply) && (code == "down" || code == "closed");
}
Json OpenRequest() {
    auto setting = [](const wchar_t *key, const wchar_t *fallback = L"") { return Utf8(SettingText(L"Database", key, fallback)); };
    auto saved = logDirectory.parent_path().parent_path() / L"Saved";
    auto type = Lower(setting(L"Type", L"sqlite")), name = setting(L"Name"), server = setting(L"ServerId");
    if (type == "sqlite")
        name = (saved / (name.empty() ? std::filesystem::path(L"ConanEconomyBank.db")
                                      : std::filesystem::path(SettingText(L"Database", L"Name", L"")))).u8string();
    if (server.empty()) {
        std::ifstream file(saved / L"serveruid.txt");
        file >> server; // the game's own ID for this server
    }
    if (server.empty())
        Fail("this server's ID (Saved\\serveruid.txt) couldn't be read; set ServerId in [Database]");
    return {{"do", "open"}, {"type", type}, {"host", setting(L"Host", L"127.0.0.1")}, {"port", SettingInt(L"Database", L"Port", 0, 0, 65535)},
            {"name", name}, {"user", setting(L"User")}, {"password", setting(L"Password")}, {"options", setting(L"Options")},
            {"server", server}};
}
void Answer(BankTask task, const Json &reply, const std::string &code) {
    BankResult result{std::move(task), code, reply.value("error", ""), reply.value("balance", int64_t{0})};
    std::lock_guard<std::mutex> lock(bankMutex);
    bankResults.push_back(std::move(result));
}
// Each returns false when the database stopped answering.
bool DoSettles() {
    for (;;) {
        BankSettle settle;
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            if (bankSettles.empty())
                return true;
            settle = bankSettles.front();
        }
        auto reply = CallBank({{"do", settle.action}, {"op", settle.op}, {"character", settle.character}, {"detail", settle.detail}});
        if (IsDown(reply))
            return false;
        if (!Worked(reply))
            LogRuntime("Economy database: couldn't " + settle.action + " " + settle.op + ": " + reply.value("error", ""));
        else if (settle.action == "cancel")
            Answer(settle.task, reply, reply.value("happened", false) ? "late" : "down");
        else if (settle.action == "refund" && reply.value("refunded", int64_t{0}) > 0)
            LogRuntime("Economy: gave " + std::to_string(settle.character) + " back " + std::to_string(reply.value("refunded", int64_t{0})) +
                       " (" + settle.detail + ")");
        else if (settle.action == "wipe")
            LogRuntime("Economy: every balance of this server was deleted");
        if (settle.action != "cancel")
            QueueWrite("DELETE FROM bank_settling WHERE op = ?1", {settle.op});
        std::lock_guard<std::mutex> lock(bankMutex); // a wipe may have cleared the queue meanwhile
        if (!bankSettles.empty() && bankSettles.front().op == settle.op)
            bankSettles.pop_front();
    }
}
bool DoCredits() {
    for (;;) {
        std::vector<BankCredit> batch;
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            batch.assign(bankCredits.begin(), bankCredits.begin() + static_cast<ptrdiff_t>(std::min<size_t>(bankCredits.size(), 100)));
        }
        if (batch.empty())
            return true;
        Json items = Json::array();
        for (auto &credit : batch)
            items.push_back({{"op", credit.op}, {"character", credit.character}, {"amount", credit.amount}, {"kind", credit.kind}, {"detail", credit.detail}});
        auto reply = CallBank({{"do", "credit"}, {"items", items}});
        if (!Worked(reply)) { // kept for the next try, whatever went wrong
            if (!IsDown(reply))
                LogRuntime("Economy database: payments refused: " + reply.value("error", ""));
            return false;
        }
        std::set<std::string> done;
        for (auto &credit : batch) {
            done.insert(credit.op);
            QueueWrite("DELETE FROM bank_credits WHERE op = ?1", {credit.op});
        }
        std::lock_guard<std::mutex> lock(bankMutex);
        bankCredits.erase(std::remove_if(bankCredits.begin(), bankCredits.end(), [&](const BankCredit &credit) { return done.count(credit.op) != 0; }),
                          bankCredits.end());
    }
}
bool DoTasks() {
    for (;;) {
        BankTask task;
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            if (bankTasks.empty())
                return true;
            task = bankTasks.front();
            bankTasks.pop_front();
        }
        Json request;
        if (task.kind == "buy")
            request = {{"do", "buy"}, {"op", task.op}, {"character", task.character}, {"amount", task.amount},
                       {"detail", std::to_string(task.quantity) + " x " + task.item.name}};
        else if (task.kind == "pay")
            request = {{"do", "transfer"}, {"op", task.op}, {"from", task.character}, {"to", task.other}, {"amount", task.amount},
                       {"fromDetail", "to " + task.otherName}, {"toDetail", "from " + task.name}};
        else
            request = {{"do", "balance"}, {"character", task.character}};
        auto reply = CallBank(request);
        if (!IsDown(reply)) {
            Answer(task, reply, Worked(reply) ? "" : reply.value("code", "bad"));
            continue;
        }
        if (task.kind == "buy")
            Settle({task.op, task.character, "refund", "no answer from the database", {}});
        if (task.kind == "pay")
            Settle({task.op, task.character, "cancel", "no answer from the database", task});
        Answer(task, reply, task.kind == "pay" ? "wait" : "down");
        return false;
    }
}
// Purchases the last run took money for but neither delivered nor gave back.
bool RecoverPurchases() {
    auto reply = CallBank({{"do", "unfinished"}});
    if (!Worked(reply))
        return false;
    for (auto &item : reply["items"])
        Settle({item["op"], item["character"], "refund", "the server stopped during the purchase", {}});
    return true;
}
void BankWorker() {
    bool open = false, recovered = false;
    uint64_t nextTryMs = 0, nextTrimMs = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(bankMutex);
            bankWake.wait_for(lock, std::chrono::seconds(1),
                              [&] { return !bankTasks.empty() || (open && (!bankCredits.empty() || !bankSettles.empty())); });
        }
        try {
            if (!enabled || !EconomyReady() || !economyAccount || !bankQueuesLoaded) {
                if (open)
                    SetBank(false, "not in use");
                open = false; // the settings are read again when it's next needed
                nextTryMs = 0;
            } else if (!open && GetTickCount64() >= nextTryMs) {
                nextTryMs = GetTickCount64() + 10000;
                LoadBankDll();
                auto reply = CallBank(OpenRequest());
                if (!Worked(reply))
                    Fail(reply.value("error", ""));
                if (!DoSettles() || (!recovered && !RecoverPurchases()) || !DoSettles())
                    Fail("it stopped answering");
                open = recovered = true;
                SetBank(true, "connected (" + Lower(Utf8(SettingText(L"Database", L"Type", L"sqlite"))) + " " + reply.value("version", "") + ")");
            }
            if (open && (!DoSettles() || !DoCredits() || !DoTasks()))
                Fail("it stopped answering");
            if (open && GetTickCount64() >= nextTrimMs) {
                nextTrimMs = GetTickCount64() + 60000;
                CallBank({{"do", "trim"}, {"days", economyHistoryDays.load()}});
            }
        } catch (const std::exception &e) {
            ++economyErrors;
            open = false;
            nextTryMs = GetTickCount64() + 10000;
            SetBank(false, std::string("not available: ") + e.what());
        }
        if (!open) { // nothing was sent for these, so they simply didn't happen
            std::lock_guard<std::mutex> lock(bankMutex);
            for (auto &task : bankTasks)
                bankResults.push_back({task, "down", "", 0});
            bankTasks.clear();
        }
    }
}

// ---- Game thread: answers ----
const char *bankPaused = "The shop is paused: its database isn't answering. Your balance is safe; try again in a few minutes.";
OnlinePlayer OnlineById(int64_t id) {
    for (auto &player : OnlinePlayers())
        if (player.characterId == id && player.controller)
            return player;
    return {};
}
std::string FinishPurchase(const OnlinePlayer &player, const BankResult &result) {
    auto &task = result.task;
    auto what = std::to_string(task.quantity) + " " + task.item.name;
    bool delivered = false;
    std::string problem = "they left before it arrived";
    try {
        if (player.character && CharacterState(player.character) != "Dead") {
            auto inventory = CharacterInventory(player.character, "backpack");
            problem = "no room in the backpack";
            if (Fits(inventory, task.item.templateId, task.quantity))
                delivered = GiveGoods(player.character, inventory, task.item.templateId, task.quantity, problem);
        }
    } catch (const std::exception &e) {
        problem = e.what();
    }
    Settle({task.op, task.character, delivered ? "finish" : "refund", what + ": " + (delivered ? "delivered" : problem), {}});
    if (!delivered)
        return "Your items couldn't be delivered, so " + Money(task.amount) + " will be back in your balance in a moment.";
    History(task.character, "buy", -task.amount, std::to_string(task.quantity) + " x " + task.item.name + " (" + task.item.key + ")");
    ++economyBought;
    return "Bought " + what + " for " + Money(task.amount) + ". You have " + Money(result.balance) + " left.";
}
std::string FinishPayment(const BankResult &result) {
    auto &task = result.task;
    if (result.code == "down")
        return "Your payment to " + task.otherName + " didn't go through; nothing was taken.";
    if (!result.code.empty() && result.code != "late")
        return "That payment couldn't be made; nothing was taken.";
    History(task.character, "pay", -task.amount, "to " + task.otherName);
    History(task.other, "paid", task.amount, "from " + task.name);
    bankBalances.erase(task.other);
    try {
        if (auto other = OnlineById(task.other); other.controller)
            SendChat(other.controller, "Global", "Server", task.name + " paid you " + Money(task.amount) + ".");
    } catch (...) {
    }
    return "You paid " + task.otherName + " " + Money(task.amount) + ".";
}
void AccountTick() {
    for (;;) {
        BankResult result;
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            if (bankResults.empty())
                return;
            result = std::move(bankResults.front());
            bankResults.pop_front();
        }
        auto &task = result.task;
        if ((task.kind == "buy" || task.kind == "pay") && result.code != "wait")
            bankBusy.erase(task.character);
        if (result.code.empty())
            bankBalances[task.character] = {result.balance, GetTickCount64()};
        if (task.kind == "read")
            continue;
        try {
            OnlinePlayer player;
            try {
                player = OnlineById(task.character);
            } catch (...) { // a paid purchase must still be settled
            }
            std::string reply;
            if (result.code == "funds")
                reply = "You don't have " + Money(task.amount) + "; nothing was taken. !balance shows what you have.";
            else if (result.code == "wait")
                reply = "The database stopped answering. You'll be told whether " + task.otherName + " was paid once it's back.";
            else if (task.kind == "pay")
                reply = FinishPayment(result);
            else if (result.code == "down")
                reply = bankPaused;
            else if (!result.code.empty())
                reply = "That couldn't be done right now; nothing was taken.";
            else if (task.kind == "buy")
                reply = FinishPurchase(player, result);
            else if (task.kind == "balance")
                reply = "You have " + Money(result.balance) + ".";
            else if (task.kind == "shop" && player.controller)
                reply = ShopPage(player.controller, "You have " + Money(result.balance) + ".", task.page);
            if (task.kind == "buy" || task.kind == "pay")
                LogRuntime("Economy: " + task.kind + " by " + std::to_string(task.character) + ": " + reply);
            if (player.controller && !reply.empty())
                SendChat(player.controller, "Global", "Server", reply);
        } catch (const std::exception &e) {
            ++economyErrors;
            LogRuntime("Economy: answering " + task.kind + " failed: " + e.what());
        }
    }
}
// !shop, !buy, !balance and !pay. The answer comes from AccountTick.
std::string AccountChat(int64_t id, uintptr_t character, const std::vector<std::string> &words, const std::string &line) {
    if (!bankUp)
        return bankPaused;
    BankTask task;
    task.kind = words[0];
    task.character = id;
    if (words[0] == "shop")
        task.page = words.size() > 1 ? WholeNumber(words[1]) : 1;
    else if (words[0] == "buy") {
        int times = 0;
        auto item = ItemToBuy(words, times);
        task.item = *item;
        task.amount = Total(item->price, times);
        task.quantity = Total(item->quantity, times);
        if (!task.amount || !task.quantity)
            return "That's too many at once.";
        if (!Fits(CharacterInventory(character, "backpack"), item->templateId, task.quantity))
            return "Your backpack doesn't have room for that; nothing was taken.";
    } else if (words[0] == "pay") {
        const char *usage = "Type !pay, a player's name and an amount, for example !pay Conan 50.";
        if (words.size() < 3)
            return usage;
        task.amount = WholeNumber(words.back());
        if (task.amount < 1)
            return usage;
        // Names can have spaces: everything between the command and the amount.
        auto from = line.find_first_not_of(' ', line.find(' ')), to = line.find_last_not_of(' ', line.rfind(' '));
        auto name = Lower(line.substr(from, to - from + 1));
        std::vector<OnlinePlayer> found;
        for (auto &player : OnlinePlayers()) {
            if (player.characterId == id)
                task.name = player.name;
            if (player.characterId && player.character && Lower(player.name) == name)
                found.push_back(player);
        }
        if (found.empty())
            return "Nobody called '" + name + "' is online. Nothing was paid.";
        if (found.size() > 1)
            return "More than one player online is called '" + name + "', so nothing was paid.";
        if (found[0].characterId == id)
            return "You can't pay yourself.";
        task.other = found[0].characterId;
        task.otherName = found[0].name;
    }
    if (words[0] == "buy" || words[0] == "pay") {
        if (!bankBusy.insert(id).second)
            return "Your last purchase or payment is still going through; try again in a moment.";
        task.op = NewOperation();
    }
    AddTask(task);
    return {};
}
