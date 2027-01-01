// ---- Shop and economy (!shop, !buy, !balance, !pay; cpsi shop, cpsi economy) ----
// Included by Runtime.cpp. Off by default. One economy runs at a time: [Economy] Currency=coins pays and charges in a
// real item (Bronze Coins) in the backpack; Currency=account (Account.inl) keeps balances in a database and never falls
// back to coins. The items for sale, coins waiting for room and the history are kept in our own SQLite file, never the game's.
//
// Threads: chat, RCON and payments run on the game thread. EconomyWorker reads the game's event log for kills and
// writes our file, so neither the log query nor a slow disk holds the game up. Only an admin's shop edit is written
// from the game thread, so its reply can say whether it was saved.
int AddUntil(uintptr_t inventory, int templateId, int quantity); // with !opencaches
constexpr int economyMaxAmount = 1000000; // most coins or items one payment or purchase may move
std::atomic<bool> economyOn{false}, economyAccount{false}, bankInstalled{false}, economySkipIdle{false}, rconEconomyOn{false},
    settingsReadRequested{false};
std::atomic<int> economyCoinItem{11020}, economyNpcKill{0}, economyBossKill{0}, economyTimeAmount{0},
    economyTimeMinutes{5}, economyHistoryDays{30}, economyNpcChance{100}, economyBossChance{100}, economyTimeChance{100};
std::atomic<uint64_t> economyPaid{0}, economyBought{0}, economyErrors{0};
std::mutex economyMutex; // the texts below and the two queues
std::string economyCoinName = "Bronze Coins";
std::vector<std::string> economyBossNames, economyNotBossNames;
struct Earning {
    int64_t character{};
    int amount{};
    std::string kind, detail;
};
std::vector<Earning> economyEarnings;                                               // worker -> game thread
using SqlValues = std::vector<std::variant<int64_t, std::string>>;
std::deque<std::pair<std::string, SqlValues>> economyWrites; // game thread -> worker

struct ShopItem {
    std::string key, name;
    int templateId{}, quantity{1};
    int64_t price{};
    bool on{true};
};
std::map<std::string, ShopItem> shopItems; // game thread only, like everything below
std::map<int64_t, int64_t> coinsWaiting;   // character -> coins that had no room yet
std::set<int64_t> toldWaiting;
bool economyLoaded = false;
std::string economyLoadError;

bool EconomyReady() {
    return economyOn && (!economyAccount || bankInstalled);
}
std::filesystem::path BankDllPath() {
    return logDirectory / L"ConanEconomyDatabase.dll";
}
void LoadBankQueues(SqliteDb &db);
std::string CoinName() {
    std::lock_guard<std::mutex> lock(economyMutex);
    return economyCoinName;
}
std::string Money(int64_t amount) {
    return std::to_string(amount) + " " + CoinName();
}
std::filesystem::path EconomyFile() {
    return logDirectory.parent_path().parent_path() / L"Saved" / L"ConanPublicServerImprovements.db";
}
void QueueWrite(std::string sql, SqlValues values) {
    std::lock_guard<std::mutex> lock(economyMutex);
    economyWrites.emplace_back(std::move(sql), std::move(values));
}
void History(int64_t character, const std::string &kind, int64_t coins, const std::string &detail) {
    QueueWrite("INSERT INTO history(at, character_id, kind, coins, detail) VALUES (strftime('%s','now'), ?1, ?2, ?3, ?4)",
               {character, kind, coins, detail});
}
void SaveWaiting(int64_t character) {
    auto found = coinsWaiting.find(character);
    if (found == coinsWaiting.end() || found->second <= 0) {
        coinsWaiting.erase(character);
        QueueWrite("DELETE FROM coins_waiting WHERE character_id = ?1", {character});
    } else
        QueueWrite("INSERT OR REPLACE INTO coins_waiting(character_id, coins) VALUES (?1, ?2)",
                   {character, found->second});
}
void LoadEconomy() {
    if (economyLoaded)
        return;
    SqliteDb db(EconomyFile(), SqliteDb::create);
    db.Begin();
    db.Exec("CREATE TABLE IF NOT EXISTS shop_items(key TEXT PRIMARY KEY, name TEXT NOT NULL, template_id INTEGER NOT NULL, "
            "quantity INTEGER NOT NULL, price INTEGER NOT NULL, enabled INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS coins_waiting(character_id INTEGER PRIMARY KEY, coins INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS history(id INTEGER PRIMARY KEY, at INTEGER NOT NULL, character_id INTEGER NOT NULL, "
            "kind TEXT NOT NULL, coins INTEGER NOT NULL, detail TEXT NOT NULL);"
            "CREATE INDEX IF NOT EXISTS history_character ON history(character_id, id);"
            "CREATE TABLE IF NOT EXISTS bank_credits(op TEXT PRIMARY KEY, character_id INTEGER NOT NULL, "
            "amount INTEGER NOT NULL, kind TEXT NOT NULL, detail TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS bank_settling(op TEXT PRIMARY KEY, character_id INTEGER NOT NULL, "
            "action TEXT NOT NULL, detail TEXT NOT NULL);");
    db.Commit();
    std::map<std::string, ShopItem> items;
    for (auto &row : db.Rows("SELECT key, name, template_id, quantity, price, enabled FROM shop_items", {}))
        items[row[0]] = {row[0],           row[1], std::stoi(row[2]), std::stoi(row[3]), std::stoll(row[4]),
                         row[5] != "0"};
    std::map<int64_t, int64_t> waiting;
    for (auto &row : db.Rows("SELECT character_id, coins FROM coins_waiting WHERE coins > 0", {}))
        waiting[std::stoll(row[0])] = std::stoll(row[1]);
    LoadBankQueues(db);
    shopItems = items;
    coinsWaiting = waiting;
    economyLoaded = true;
    LogRuntime("Economy ready: " + std::to_string(shopItems.size()) + " shop items");
}
void NeedEconomy() {
    if (!economyOn)
        Fail("the economy is off (cpsi economy set enabled true turns it on)");
    if (!EconomyReady())
        Fail("Currency=account needs ConanEconomyDatabase.dll next to winmm.dll; or use cpsi economy set currency coins");
    LoadEconomy();
}

// ---- Payments ----
int CoinsHeld(uintptr_t character) {
    return TemplateCount(CharacterInventory(character, "backpack"), economyCoinItem);
}
bool Fits(uintptr_t inventory, int templateId, int quantity) {
    auto needed = Return<int>(Invoke(inventory, "GetSpaceNeededForItems",
                                     {{"TemplateId", Int(templateId)}, {"count", Int(quantity)}}, "IntProperty", 4));
    if (needed < 0)
        Fail("the game doesn't know item " + std::to_string(templateId));
    return needed <= Return<int>(Invoke(inventory, "GetFreeSpaceCount", {}, "IntProperty", 4));
}
// Removes up to `quantity` and returns how many really went.
int RemoveItems(uintptr_t inventory, int templateId, int quantity) {
    auto before = TemplateCount(inventory, templateId);
    Invoke(inventory, "ValidatedDeleteItemsByTemplate",
           {{"TemplateId", Int(templateId)}, {"Context", None()}, {"quantity", Int(quantity)}}, "BoolProperty", 1);
    return before - TemplateCount(inventory, templateId);
}
// Moves waiting coins into the backpack, as many as fit. Returns how many arrived.
int DeliverWaiting(uintptr_t character, int64_t id) {
    auto found = coinsWaiting.find(id);
    if (found == coinsWaiting.end() || found->second <= 0)
        return 0;
    auto inventory = CharacterInventory(character, "backpack");
    int coin = economyCoinItem;
    int fits = static_cast<int>(std::min<int64_t>(found->second, economyMaxAmount));
    if (!Fits(inventory, coin, fits)) {
        int low = 0, high = fits; // low fits, high doesn't
        while (high - low > 1) {
            auto middle = low + (high - low) / 2;
            (Fits(inventory, coin, middle) ? low : high) = middle;
        }
        fits = low;
    }
    if (fits <= 0)
        return 0;
    auto before = TemplateCount(inventory, coin);
    try {
        AddUntil(inventory, coin, fits);
    } catch (const std::exception &e) {
        LogRuntime("Economy: adding coins stopped early for " + std::to_string(id) + ": " + e.what());
    }
    auto arrived = TemplateCount(inventory, coin) - before;
    if (arrived > 0) {
        found->second -= arrived;
        SaveWaiting(id);
        try {
            SendLootNotification(character, coin, arrived);
        } catch (...) {
        }
    }
    return arrived;
}
void Owe(int64_t character, int64_t coins) {
    if (coins <= 0)
        return;
    coinsWaiting[character] += coins;
    SaveWaiting(character);
}

// ---- Shop ----
void CheckShopItem(const ShopItem &item) {
    if (item.key.empty() || item.key.size() > 32 ||
        item.key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
        Fail("the key is what players type: 1 to 32 letters, digits, - or _");
    // The dialog is rich text, where < starts a tag.
    if (item.name.empty() || item.name.find_first_of("<>") != std::string::npos)
        Fail("the name can't be empty or contain < or >");
    if (!economyAccount && item.templateId == economyCoinItem)
        Fail("the shop can't trade the item it uses as money");
}
void SaveShopItem(const ShopItem &item) {
    CheckShopItem(item);
    auto changed = shopItems;
    changed[item.key] = item;
    SqliteDb db(EconomyFile(), SqliteDb::readWrite);
    db.Run("INSERT OR REPLACE INTO shop_items(key, name, template_id, quantity, price, enabled) "
           "VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
           {item.key, item.name, int64_t(item.templateId), int64_t(item.quantity), item.price, int64_t(item.on)});
    shopItems = changed;
}
std::string ItemText(const ShopItem &item) {
    return item.name + (item.quantity > 1 ? " x" + std::to_string(item.quantity) : "");
}
ShopItem *OnSale(const std::string &key) {
    auto found = shopItems.find(Lower(key));
    // An item that has since become the money (economy set coinitem) can't be traded for itself.
    return found == shopItems.end() || !found->second.on || (!economyAccount && found->second.templateId == economyCoinItem)
               ? nullptr
               : &found->second;
}
int WholeNumber(const std::string &text) {
    int value = 0;
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string::npos)
        return 0;
    for (char c : text)
        value = value * 10 + (c - '0');
    return value;
}
// The total for `times` lots, or 0 when it is more than one purchase may move.
int Total(int64_t each, int times) {
    auto total = each * times;
    return total <= 0 || total > economyMaxAmount ? 0 : static_cast<int>(total);
}
std::string ShopPage(uintptr_t controller, const std::string &held, int page) {
    std::vector<const ShopItem *> listed;
    for (auto &[key, item] : shopItems)
        if (OnSale(key))
            listed.push_back(&item);
    if (listed.empty())
        return "Nothing is for sale yet.";
    constexpr int pageSize = 12;
    int pages = (static_cast<int>(listed.size()) + pageSize - 1) / pageSize;
    page = std::clamp(page, 1, pages);
    std::string text = held + "\n\n";
    for (size_t i = static_cast<size_t>(page - 1) * pageSize; i < listed.size() && i < static_cast<size_t>(page) * pageSize;
         ++i)
        text += listed[i]->key + ": " + ItemText(*listed[i]) + " - " + Money(listed[i]->price) + "\n";
    text += "\nType in chat: !buy key, with a number for more than one (!buy key 3).";
    if (pages > 1)
        text += "\nPage " + std::to_string(page) + " of " + std::to_string(pages) + ". !shop 2 shows page 2.";
    SendMessageBox(controller, "Shop", text);
    return {}; // the dialog is the reply
}
// Puts bought items in the backpack: all of them, or none.
bool GiveGoods(uintptr_t character, uintptr_t inventory, int templateId, int quantity, std::string &problem) {
    auto before = TemplateCount(inventory, templateId);
    std::string error;
    try {
        AddUntil(inventory, templateId, quantity);
    } catch (const std::exception &e) {
        error = e.what();
    }
    auto arrived = TemplateCount(inventory, templateId) - before;
    if (arrived != quantity) {
        auto back = arrived > 0 ? RemoveItems(inventory, templateId, arrived) : 0;
        problem = std::to_string(arrived) + " of " + std::to_string(quantity) + " arrived, " + std::to_string(back) + " taken back " + error;
        return false;
    }
    try {
        SendLootNotification(character, templateId, quantity);
    } catch (...) {
    }
    return true;
}
std::string Buy(uintptr_t character, int64_t id, const ShopItem &item, int times) {
    auto price = Total(item.price, times), quantity = Total(item.quantity, times);
    if (!price || !quantity)
        return "That's too many at once.";
    auto inventory = CharacterInventory(character, "backpack");
    int coin = economyCoinItem;
    auto held = TemplateCount(inventory, coin);
    if (held < price)
        return ItemText(item) + (times > 1 ? " (" + std::to_string(times) + " lots)" : "") + " costs " + Money(price) +
               "; you have " + std::to_string(held) + " in your backpack.";
    if (!Fits(inventory, item.templateId, quantity))
        return "Your backpack doesn't have room for that; nothing was taken.";
    // The coins go first. If they can't all be taken, or the goods don't all arrive, everything is put back; coins
    // that somehow don't fit any more wait for the player instead of being lost.
    auto taken = RemoveItems(inventory, coin, price);
    if (taken != price) {
        Owe(id, taken);
        DeliverWaiting(character, id);
        return "Your coins couldn't be taken right now; nothing was bought.";
    }
    std::string problem;
    if (!GiveGoods(character, inventory, item.templateId, quantity, problem)) {
        Owe(id, price);
        DeliverWaiting(character, id);
        History(id, "refund", price, item.key + ": " + problem);
        LogRuntime("Economy: refunded " + std::to_string(id) + " for " + item.key + ": " + problem);
        return "Your items couldn't be delivered, so you've been refunded.";
    }
    History(id, "buy", -price, std::to_string(quantity) + " x " + item.name + " (" + item.key + ")");
    ++economyBought;
    return "Bought " + std::to_string(quantity) + " " + item.name + " for " + Money(price) + ". You have " +
           std::to_string(held - price) + " left.";
}
bool IsEconomyChat(const std::string &command) {
    return command == "shop" || command == "buy" || command == "balance" || command == "pay";
}
// The item and number of lots in "buy <key> [times]". Throws a ChatReply when they aren't right.
struct ChatReply {
    std::string text;
};
const ShopItem *ItemToBuy(const std::vector<std::string> &words, int &times) {
    if (words.size() < 2 || words.size() > 3)
        throw ChatReply{"Type !buy and an item's key from !shop, for example !buy iron 2."};
    auto item = OnSale(words[1]);
    if (!item)
        throw ChatReply{"There's no '" + words[1] + "' in the shop. !shop lists what there is."};
    times = words.size() > 2 ? WholeNumber(words[2]) : 1;
    if (times < 1)
        throw ChatReply{"The number must be a whole number, 1 or more."};
    return item;
}
#include "Account.inl"
// One player command. An empty reply means the dialog answered.
std::string EconomyChat(uintptr_t controller, uintptr_t character, int64_t id, const std::string &line) try {
    if (!EconomyReady())
        return "The shop is closed.";
    LoadEconomy();
    if (CharacterState(character) == "Dead")
        return "Spawn your character first, then try again.";
    auto words = SplitWords(line);
    if (economyAccount)
        return AccountChat(id, character, words, line);
    if (words[0] == "pay")
        return "!pay is for account balances. Coins are an item here: hand them over in game.";
    if (words[0] == "shop")
        return ShopPage(controller, "You have " + Money(CoinsHeld(character)) + " in your backpack.", words.size() > 1 ? WholeNumber(words[1]) : 1);
    if (words[0] == "balance") {
        auto waiting = coinsWaiting.count(id) ? coinsWaiting[id] : 0;
        return "You have " + Money(CoinsHeld(character)) + " in your backpack" +
               (waiting ? ", and " + std::to_string(waiting) + " waiting until it has room." : ".");
    }
    int times = 0;
    auto item = ItemToBuy(words, times);
    return Buy(character, id, *item, times);
} catch (const ChatReply &reply) {
    return reply.text;
}
std::string EconomyHelp() {
    return EconomyReady() ? " !shop lists what's for sale, !buy buys it, !balance counts your " + CoinName() +
                                (economyAccount ? ", !pay gives some to another player." : ".")
                          : std::string();
}

// ---- Rewards ----
// How many of `tries` rewards pay out, each with its own `percent` chance.
int64_t LuckyOnes(int64_t tries, int percent) {
    if (percent >= 100)
        return tries;
    thread_local std::mt19937 random{std::random_device{}()};
    return std::binomial_distribution<int64_t>(tries, std::max(percent, 0) / 100.0)(random);
}
struct OnlineTime {
    uint64_t seenAt{}, earnedMs{};
    Vector3 at{};
};
std::map<int64_t, OnlineTime> onlineTime;
// Game thread, every 5 seconds: pays kills the worker found, counts time online, and delivers coins that wait.
void EconomyTick() {
    static uint64_t nextMs = 0, nextErrorLogMs = 0;
    auto now = GetTickCount64();
    if (now < nextMs)
        return;
    nextMs = now + 5000;
    if (!EconomyReady()) {
        onlineTime.clear();
        std::lock_guard<std::mutex> lock(economyMutex);
        economyEarnings.clear();
        return;
    }
    try {
        LoadEconomy();
        std::vector<Earning> earned;
        {
            std::lock_guard<std::mutex> lock(economyMutex);
            earned.swap(economyEarnings);
        }
        int timeAmount = economyTimeAmount;
        if (timeAmount <= 0)
            onlineTime.clear();
        else {
            // Someone missing from one look (offline, or between bodies) starts counting again from their next.
            std::map<int64_t, OnlineTime> still;
            auto period = static_cast<uint64_t>(economyTimeMinutes) * 60000;
            for (auto &player : OnlinePlayers()) {
                if (!player.characterId || !player.character)
                    continue;
                OnlineTime entry{now, 0, Location(player.character)};
                auto old = onlineTime.find(player.characterId);
                if (old != onlineTime.end()) {
                    entry.earnedMs = old->second.earnedMs;
                    auto dx = entry.at.x - old->second.at.x, dy = entry.at.y - old->second.at.y;
                    // Idle check: a look only counts when they moved at least half a metre since the last one.
                    if (!economySkipIdle || dx * dx + dy * dy >= 2500)
                        entry.earnedMs += now - old->second.seenAt;
                    if (entry.earnedMs >= period) {
                        entry.earnedMs -= period;
                        if (LuckyOnes(1, economyTimeChance))
                            earned.push_back({player.characterId, timeAmount, "time",
                                          std::to_string(economyTimeMinutes.load()) + " minutes online"});
                    }
                }
                still[player.characterId] = entry;
            }
            onlineTime.swap(still);
        }
        for (auto &earning : earned) {
            if (economyAccount)
                AddCredit(earning.character, earning.amount, earning.kind, earning.detail);
            else
                Owe(earning.character, earning.amount);
            History(earning.character, earning.kind, earning.amount, earning.detail);
            economyPaid += static_cast<uint64_t>(earning.amount);
        }
        if (coinsWaiting.empty() || economyAccount)
            return;
        for (auto &player : OnlinePlayers()) {
            if (!player.character || !coinsWaiting.count(player.characterId))
                continue;
            if (CharacterState(player.character) == "Dead")
                continue;
            DeliverWaiting(player.character, player.characterId);
            auto left = coinsWaiting.find(player.characterId);
            if (left == coinsWaiting.end())
                toldWaiting.erase(player.characterId);
            else if (toldWaiting.insert(player.characterId).second)
                SendChat(player.controller, "Global", "Server",
                         "Your backpack is full: " + Money(left->second) + " are waiting until it has room.");
        }
    } catch (const std::exception &e) {
        ++economyErrors;
        if (now >= nextErrorLogMs) {
            nextErrorLogMs = now + 600000;
            LogRuntime(std::string("Economy: rewards failed: ") + e.what());
        }
    }
}
bool IsBoss(const std::string &npc) {
    auto has = [&](const std::vector<std::string> &parts) {
        return std::any_of(parts.begin(), parts.end(),
                           [&](const std::string &part) { return npc.find(part) != std::string::npos; });
    };
    std::lock_guard<std::mutex> lock(economyMutex);
    return has(economyBossNames) && !has(economyNotBossNames);
}
// NPC deaths are event type 86 in the game's own log, with the killer's character ID. The game counts each death
// twice (stack 2), and several alike share one row, so kills are half the stack, rounded up. The newest rows are
// read again each time and only the difference is paid, in case the game adds to a row it has already written.
// Kills from before the rewards were turned on, or from before this start, are never paid.
struct KillReader {
    std::map<int64_t, int64_t> counted; // row -> kills already seen
    int64_t newest = -1;                // -1: not started
    void Poll() {
        int npcPay = economyNpcKill, bossPay = economyBossKill;
        if (!EconomyReady() || (npcPay <= 0 && bossPay <= 0)) {
            newest = -1;
            counted.clear();
            return;
        }
        SqliteDb db(logDirectory.parent_path().parent_path() / L"Saved" / L"game_0.db", SqliteDb::readOnly);
        auto top = db.Run("SELECT ifnull(max(rowid), 0) FROM game_events", {});
        bool starting = newest < 0 || top < newest; // renumbered or cleared: start again rather than pay old rows
        if (starting)
            counted.clear();
        constexpr int64_t reread = 500;
        auto from = std::max<int64_t>(0, (starting ? top : newest) - reread);
        std::vector<Earning> found;
        for (auto &row : db.Rows("SELECT rowid, objectName, causerId, stack FROM game_events "
                                 "WHERE rowid > ?1 AND rowid <= ?2 AND eventType = 86 AND causerId > 0",
                                 {from, top})) {
            auto id = std::stoll(row[0]), kills = (std::stoll(row[3]) + 1) / 2;
            auto &seen = counted[id];
            auto fresh = kills - seen;
            seen = std::max(seen, kills);
            if (starting || fresh <= 0)
                continue;
            auto boss = IsBoss(row[1]);
            fresh = LuckyOnes(fresh, boss ? economyBossChance : economyNpcChance); // already counted, so no second roll
            if (fresh <= 0)
                continue;
            auto pay = std::min<int64_t>((boss ? bossPay : npcPay) * fresh, economyMaxAmount);
            if (pay > 0)
                found.push_back({std::stoll(row[2]), static_cast<int>(pay), boss ? "boss" : "npc",
                                 (fresh > 1 ? std::to_string(fresh) + " x " : "") + row[1]});
        }
        newest = top;
        counted.erase(counted.begin(), counted.upper_bound(top - 2 * reread));
        if (!found.empty()) {
            std::lock_guard<std::mutex> lock(economyMutex);
            economyEarnings.insert(economyEarnings.end(), found.begin(), found.end());
        }
    }
};
void FlushEconomyWrites() {
    std::deque<std::pair<std::string, SqlValues>> writes;
    {
        std::lock_guard<std::mutex> lock(economyMutex);
        writes.swap(economyWrites);
    }
    if (writes.empty())
        return;
    try {
        SqliteDb db(EconomyFile(), SqliteDb::readWrite);
        db.Begin();
        for (auto &[sql, values] : writes)
            db.Run(sql.c_str(), values);
        db.Commit();
    } catch (...) {
        std::lock_guard<std::mutex> lock(economyMutex); // keep them, in order, for the next try
        economyWrites.insert(economyWrites.begin(), writes.begin(), writes.end());
        throw;
    }
}
// Drops history older than HistoryDays. Looks only at the oldest rows, a few thousand at a time, so it never holds the
// file for long; SQLite reuses the space.
void TrimHistory() {
    if (!std::filesystem::exists(EconomyFile()))
        return;
    SqliteDb db(EconomyFile(), SqliteDb::readWrite);
    if (!db.Run("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'history'", {}))
        return;
    db.Run("DELETE FROM history WHERE id IN (SELECT id FROM history ORDER BY id LIMIT 5000) "
           "AND at < CAST(strftime('%s','now') AS INTEGER) - ?1 * 86400",
           {static_cast<int64_t>(economyHistoryDays)});
}
void EconomyWorker() {
    KillReader kills;
    uint64_t nextErrorLogMs = 0;
    for (uint64_t tick = 0;; ++tick) {
        Sleep(1000);
        for (bool polling : {false, true})
            try {
                if (!polling) {
                    FlushEconomyWrites();
                    if (EconomyReady() && tick % 60 == 30)
                        TrimHistory();
                }
                else if (enabled && tick % 5 == 0)
                    kills.Poll();
            } catch (const std::exception &e) {
                ++economyErrors;
                if (GetTickCount64() >= nextErrorLogMs) {
                    nextErrorLogMs = GetTickCount64() + 600000;
                    LogRuntime(std::string("Economy: ") + (polling ? "reading kills" : "saving") + " failed: " + e.what());
                }
            }
    }
}

// ---- Settings ----
struct EconomySetting {
    const char *name;    // cpsi economy set <name>
    const wchar_t *key;  // [Economy] in the ini
    const wchar_t *fallback;
    int low, high; // numbers; low > high: text
    const char *help;
};
const EconomySetting economySettings[] = {
    {"enabled", L"Enabled", L"false", 1, 0, "true or false"},
    {"currency", L"Currency", L"coins", 1, 0, "coins, or account (needs ConanEconomyDatabase.dll)"},
    {"coinitem", L"CoinItem", L"11020", 1, INT32_MAX, "item ID used as money"},
    {"coinname", L"CoinName", L"Bronze Coins", 1, 0, "what it is called"},
    {"npckill", L"NpcKill", L"0", 0, 100000, "coins per NPC kill, 0 = none"},
    {"bosskill", L"BossKill", L"0", 0, 100000, "coins per boss kill, 0 = none"},
    {"npcchance", L"NpcChance", L"100", 1, 100, "percent of NPC kills that pay, 100 = all"},
    {"bosschance", L"BossChance", L"100", 1, 100, "percent of boss kills that pay, 100 = all"},
    {"timechance", L"TimeChance", L"100", 1, 100, "percent of time payments that pay, 100 = all"},
    {"timeamount", L"TimeAmount", L"0", 0, 100000, "coins for time online, 0 = none"},
    {"timeminutes", L"TimeMinutes", L"5", 1, 1440, "minutes online between payments"},
    {"skipidle", L"TimeSkipIdle", L"false", 1, 0, "true: time only counts while they move"},
    {"bossnames", L"BossNames", L"Boss,boss,King,Dragon", 1, 0, "NPC name parts that make a boss, comma separated"},
    {"notbossnames", L"NotBossNames", L"Illusion,Hatchling", 1, 0, "name parts that never do"},
    {"historydays", L"HistoryDays", L"30", 1, 3650, "days of payments and purchases to keep"}};
std::vector<std::string> NameParts(const std::string &text) {
    std::vector<std::string> parts;
    std::istringstream stream(text);
    for (std::string part; std::getline(stream, part, ',');) {
        part.erase(0, part.find_first_not_of(' '));
        part.erase(part.find_last_not_of(' ') + 1);
        if (!part.empty())
            parts.push_back(part);
    }
    return parts;
}
// Worker thread, from ReadSettings. Returns the summary for the settings log line.
std::string ReadEconomySettings() {
    economyCoinItem = SettingInt(L"Economy", L"CoinItem", 11020, 1, INT32_MAX);
    economyNpcKill = SettingInt(L"Economy", L"NpcKill", 0, 0, 100000);
    economyBossKill = SettingInt(L"Economy", L"BossKill", 0, 0, 100000);
    economyTimeAmount = SettingInt(L"Economy", L"TimeAmount", 0, 0, 100000);
    economyTimeMinutes = SettingInt(L"Economy", L"TimeMinutes", 5, 1, 1440);
    economyNpcChance = SettingInt(L"Economy", L"NpcChance", 100, 1, 100);
    economyBossChance = SettingInt(L"Economy", L"BossChance", 100, 1, 100);
    economyTimeChance = SettingInt(L"Economy", L"TimeChance", 100, 1, 100);
    economyHistoryDays = SettingInt(L"Economy", L"HistoryDays", 30, 1, 3650);
    economySkipIdle = SettingBool(L"Economy", L"TimeSkipIdle", false);
    auto name = Utf8(SettingText(L"Economy", L"CoinName", L"Bronze Coins"));
    // Anything but "coins" counts as account: a typo must close the shop, not switch economies.
    economyAccount = Lower(Utf8(SettingText(L"Economy", L"Currency", L"coins"))) != "coins";
    {
        std::lock_guard<std::mutex> lock(economyMutex);
        economyCoinName = name.empty() || name.find_first_of("<>") != std::string::npos ? "coins" : name;
        economyBossNames = NameParts(Utf8(SettingText(L"Economy", L"BossNames", L"Boss,boss,King,Dragon")));
        economyNotBossNames = NameParts(Utf8(SettingText(L"Economy", L"NotBossNames", L"Illusion,Hatchling")));
    }
    bankInstalled = GetFileAttributesW(BankDllPath().c_str()) != INVALID_FILE_ATTRIBUTES;
    economyOn = SettingBool(L"Economy", L"Enabled", false);
    if (!economyOn)
        return "off";
    if (!EconomyReady())
        return "closed (Currency isn't coins, and account needs ConanEconomyDatabase.dll next to winmm.dll)";
    auto chance = [](int percent) { return percent < 100 ? " at " + std::to_string(percent) + "%" : std::string(); };
    return "on (" + (economyAccount ? "account balances" : "item " + std::to_string(economyCoinItem)) + ", NPC kill " + std::to_string(economyNpcKill) +
           chance(economyNpcChance) + ", boss kill " + std::to_string(economyBossKill) + chance(economyBossChance) + ", " +
           std::to_string(economyTimeAmount) + " per " + std::to_string(economyTimeMinutes) + " minutes" +
           chance(economyTimeChance) + (economySkipIdle ? ", idle time skipped)" : ")");
}

// ---- cpsi shop, cpsi economy ----
void NeedEconomyGroup() {
    if (!rconEconomyOn)
        Fail("changes are off; set Economy=true in the [RconCommands] section of ConanPublicServerImprovements.ini");
}
int64_t Price(const std::string &text) {
    return PositiveInt(text, "the price", economyMaxAmount);
}
Json ShopJson(const ShopItem &item) {
    return {{"key", item.key}, {"name", item.name}, {"templateId", item.templateId}, {"quantity", item.quantity},
            {"price", item.price}, {"onSale", item.on}};
}
std::string ShopLine(const ShopItem &item) {
    return item.key + " | " + ItemText(item) + " | item " + std::to_string(item.templateId) + " | price " + std::to_string(item.price) +
           (item.on ? "" : " | hidden");
}
std::string CmdShop(const std::vector<std::string> &words) {
    auto action = words.size() > 1 ? Lower(words[1]) : std::string("list");
    if (action == "list") {
        LoadEconomy();
        Json list = Json::array();
        std::string closed = EconomyReady() ? "" : " The shop is closed (cpsi economy shows why); it can still be filled.";
        std::string text = std::to_string(shopItems.size()) + " shop items, prices in " + CoinName() + "." + closed;
        for (auto &[key, item] : shopItems) {
            list.push_back(ShopJson(item));
            text += "\n" + ShopLine(item);
        }
        if (cpsiData)
            *cpsiData = {{"open", EconomyReady() && (!economyAccount || bankUp)}, {"currency", CoinName()}, {"items", list}};
        return shopItems.empty() ? "Nothing is for sale yet (cpsi shop add)." + closed : text;
    }
    NeedEconomyGroup();
    LoadEconomy(); // the shop can be filled before it opens
    std::string reply;
    if (action == "add") {
        Need(words, 7, "shop add <key> <item id> <quantity> <price> <name>");
        ShopItem item;
        item.key = Lower(words[2]);
        if (shopItems.count(item.key))
            Fail("there is already a '" + item.key + "'; use shop set, or remove it first");
        item.templateId = PositiveInt(words[3], "the item ID", INT32_MAX);
        item.quantity = PositiveInt(words[4], "the quantity", 100000);
        item.price = Price(words[5]);
        item.name = NameFrom(words, 6, 64);
        SaveShopItem(item);
        reply = "Added " + ShopLine(item);
    } else if (action == "set") {
        Need(words, 5, "shop set <key> name|item|quantity|price|onsale <value>");
        auto found = shopItems.find(Lower(words[2]));
        if (found == shopItems.end())
            Fail("there is no '" + words[2] + "' in the shop");
        auto item = found->second;
        auto field = Lower(words[3]);
        if (field == "name")
            item.name = NameFrom(words, 4, 64);
        else if (field == "item")
            item.templateId = PositiveInt(words[4], "the item ID", INT32_MAX);
        else if (field == "quantity")
            item.quantity = PositiveInt(words[4], "the quantity", 100000);
        else if (field == "price")
            item.price = Price(words[4]);
        else if (field == "onsale" && (Lower(words[4]) == "true" || Lower(words[4]) == "false"))
            item.on = Lower(words[4]) == "true";
        else
            Fail("set name, item, quantity, price or onsale (true or false)");
        SaveShopItem(item);
        reply = "Changed " + ShopLine(item);
    } else if (action == "remove") {
        Need(words, 3, "shop remove <key>");
        auto key = Lower(words[2]);
        if (!shopItems.count(key))
            Fail("there is no '" + key + "' in the shop");
        SqliteDb db(EconomyFile(), SqliteDb::readWrite);
        db.Run("DELETE FROM shop_items WHERE key = ?1", {key});
        shopItems.erase(key);
        reply = "Removed " + key;
    } else
        Fail("use shop list, add, set or remove");
    if (cpsiData)
        *cpsiData = {{"items", shopItems.size()}};
    LogRuntime("RCON: " + reply);
    return reply + ".";
}
std::string SetEconomy(const std::vector<std::string> &words) {
    Need(words, 4, "economy set <setting> <value>");
    const EconomySetting *setting = nullptr;
    for (auto &candidate : economySettings)
        if (Lower(words[2]) == candidate.name)
            setting = &candidate;
    if (!setting)
        Fail("no setting '" + words[2] + "'; cpsi economy lists them");
    auto value = NameFrom(words, 3, 200);
    std::string name = setting->name;
    if (setting->low <= setting->high) {
        char *end{};
        auto number = strtoll(value.c_str(), &end, 10);
        if (*end || number < setting->low || number > setting->high)
            Fail(name + " must be a whole number from " + std::to_string(setting->low) + " to " +
                 std::to_string(setting->high));
        value = std::to_string(number);
    } else if (name == "enabled" || name == "skipidle") {
        value = Lower(value);
        if (value != "true" && value != "false")
            Fail(name + " must be true or false");
    } else if (name == "currency") {
        value = Lower(value);
        if (value == "account" && GetFileAttributesW(BankDllPath().c_str()) == INVALID_FILE_ATTRIBUTES)
            Fail("account balances need ConanEconomyDatabase.dll next to winmm.dll, and it isn't there; nothing was changed");
        if (value != "coins" && value != "account")
            Fail("currency must be coins or account");
    } else if (name == "coinname" && value.find_first_of("<>") != std::string::npos)
        Fail("the name can't contain < or >");
    auto path = SettingsPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        path = ServerConfigDirectory(logDirectory) / L"ConanPublicServerImprovements.ini";
    auto wide = WideText(value);
    if (!WritePrivateProfileStringW(L"Economy", setting->key, wide.data(), path.c_str()))
        Fail("the ini couldn't be written (Windows error " + std::to_string(GetLastError()) + ")");
    if (Utf8(SettingText(L"Economy", setting->key, L"")) != value)
        Fail("the ini doesn't have the new value; it may be read-only, or the text may have letters it can't hold");
    settingsReadRequested = true;
    LogRuntime("RCON: economy " + name + " set to " + value);
    return name + " is now " + value + ". It applies within a second.";
}
std::string CmdEconomy(const std::vector<std::string> &words) {
    auto action = words.size() > 1 ? Lower(words[1]) : std::string("status");
    if (action == "status") {
        std::string database;
        size_t unsent = 0;
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            database = !bankInstalled ? "ConanEconomyDatabase.dll isn't installed" : bankDetail;
            unsent = bankCredits.size();
        }
        std::string state = !economyOn                   ? "off"
                            : !economyAccount            ? "on"
                            : !bankInstalled             ? "closed: account needs ConanEconomyDatabase.dll"
                            : !bankUp                    ? "paused: the database is " + database
                                                         : "on";
        Json values = Json::object();
        std::string text = "Economy " + state + ". " + std::to_string(economyPaid) + " coins earned, " +
                           std::to_string(economyBought) + " purchases, " + std::to_string(economyErrors) + " errors since the server started.";
        if (economyAccount)
            text += "\nDatabase: " + database + (unsent ? "; " + std::to_string(unsent) + " payments waiting to be sent" : "") + ".";
        for (auto &setting : economySettings) {
            auto value = Utf8(SettingText(L"Economy", setting.key, setting.fallback));
            values[setting.name] = value;
            text += std::string("\n") + setting.name + " = " + value + " | " + setting.help;
        }
        if (cpsiData)
            *cpsiData = {{"state", state}, {"settings", values}, {"paid", economyPaid.load()},
                         {"database", {{"installed", bankInstalled.load()}, {"up", bankUp.load()}, {"detail", database}, {"unsent", unsent}}},
                         {"bought", economyBought.load()}, {"errors", economyErrors.load()}};
        return text;
    }
    if (action == "set") {
        NeedEconomyGroup();
        return SetEconomy(words);
    }
    if (action == "give") {
        NeedEconomyGroup();
        NeedEconomy();
        Need(words, 4, "economy give <player> <amount>");
        auto player = FindPlayer(words[2]);
        auto amount = PositiveInt(words[3], "the amount", economyMaxAmount);
        if (!player.characterId)
            Fail("their character ID isn't known yet");
        if (economyAccount) {
            AddCredit(player.characterId, amount, "admin", "given over RCON");
            History(player.characterId, "admin", amount, "given over RCON");
            LogRuntime("RCON: gave " + Who(player) + " " + Money(amount));
            return "Gave " + Who(player) + " " + Money(amount) + (bankUp ? "." : "; it arrives when the database is back.");
        }
        Owe(player.characterId, amount);
        History(player.characterId, "admin", amount, "given over RCON");
        auto arrived = CharacterState(player.character) == "Dead" ? 0 : DeliverWaiting(player.character, player.characterId);
        LogRuntime("RCON: gave " + Who(player) + " " + Money(amount));
        return "Gave " + Who(player) + " " + Money(amount) + "; " + std::to_string(arrived) + " arrived now" +
               (arrived < amount ? ", the rest waits for room." : ".");
    }
    if (action == "balance") {
        NeedEconomy();
        Need(words, 3, "economy balance <player>");
        auto player = FindPlayer(words[2]);
        if (economyAccount) {
            auto known = bankBalances.find(player.characterId);
            if (known == bankBalances.end() || GetTickCount64() - known->second.atMs > 10000) {
                BankTask task;
                task.kind = "read";
                task.character = player.characterId;
                AddTask(task);
                Fail(bankUp ? "reading it from the database; ask again in a second" : "the database isn't answering");
            }
            if (cpsiData)
                *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"held", known->second.balance}, {"waiting", 0}};
            return Who(player) + " has " + Money(known->second.balance) + ".";
        }
        auto held = CoinsHeld(player.character);
        auto waiting = coinsWaiting.count(player.characterId) ? coinsWaiting[player.characterId] : 0;
        if (cpsiData)
            *cpsiData = {{"characterId", std::to_string(player.characterId)}, {"held", held}, {"waiting", waiting}};
        return Who(player) + " has " + Money(held) + " in their backpack and " + std::to_string(waiting) + " waiting.";
    }
    if (action == "wipe") {
        NeedEconomyGroup();
        LoadEconomy();
        if (words.size() != 3 || Lower(words[2]) != "confirm")
            Fail("this deletes every player's " + CoinName() + (economyAccount ? " balance" : " still waiting for them") +
                 " and the history on this server, for after a full wipe. Items for sale stay. To do it: cpsi economy wipe confirm");
        coinsWaiting.clear();
        toldWaiting.clear();
        onlineTime.clear();
        bankBalances.clear();
        {
            std::lock_guard<std::mutex> lock(economyMutex);
            economyEarnings.clear();
        }
        for (auto table : {"coins_waiting", "history", "bank_credits", "bank_settling"})
            QueueWrite(std::string("DELETE FROM ") + table, {});
        {
            std::lock_guard<std::mutex> lock(bankMutex);
            bankCredits.clear();
            bankSettles.clear();
        }
        if (economyAccount)
            Settle({"wipe", 0, "wipe", "", {}});
        LogRuntime("RCON: economy wiped");
        return !economyAccount ? "Deleted the waiting coins and the history. Coins players already hold are theirs."
               : bankUp        ? "Deleting every balance and the history now."
                               : "The database isn't answering; every balance is deleted as soon as it's back, before anyone can spend.";
    }
    if (action == "history") {
        LoadEconomy();
        int64_t character = 0;
        if (words.size() > 2) // by ID, so it works for someone offline too
            character = words[2].find_first_not_of("0123456789") == std::string::npos && words[2].size() < 19
                            ? std::stoll(words[2])
                            : FindPlayer(words[2]).characterId;
        SqliteDb db(EconomyFile(), SqliteDb::readOnly);
        Json list = Json::array();
        std::string text = "Newest first: time (UTC) | character | kind | coins | detail";
        for (auto &row : db.Rows("SELECT datetime(at, 'unixepoch'), character_id, kind, coins, detail FROM history "
                                 "WHERE ?1 = 0 OR character_id = ?1 ORDER BY id DESC LIMIT 50",
                                 {character})) {
            list.push_back({{"at", row[0]}, {"characterId", row[1]}, {"kind", row[2]}, {"coins", std::stoll(row[3])},
                            {"detail", row[4]}});
            text += "\n" + row[0] + " | " + row[1] + " | " + row[2] + " | " + row[3] + " | " + row[4];
        }
        if (cpsiData)
            *cpsiData = {{"entries", list}};
        return text;
    }
    Fail("use economy, or economy set, give, balance, history or wipe");
}
