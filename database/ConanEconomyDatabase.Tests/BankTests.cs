using System.Text.Json.Nodes;

namespace ConanEconomyDatabase.Tests;

/// <summary>
/// The same checks on every kind of database. SQLite always runs, on a temporary file. The others run when their
/// variable is set to "host;port;database;user;password;options": CPSI_TEST_SQLSERVER, CPSI_TEST_MYSQL,
/// CPSI_TEST_MARIADB, CPSI_TEST_POSTGRES. Use throwaway databases. An empty user for SQL Server means Windows sign-in.
/// </summary>
public abstract class BankTests(string kind)
{
    private BankSettings? Settings()
    {
        var server = Guid.NewGuid().ToString("N"); // every test has its own "game server"
        if (kind == "SQLITE")
            return new BankSettings(DatabaseType.Sqlite, server, Path.Combine(Path.GetTempPath(), $"cpsi-bank-{server}.db"));
        if (Environment.GetEnvironmentVariable("CPSI_TEST_" + kind) is not { Length: > 0 } value)
            return null;
        var parts = value.Split(';', 6);
        var type = kind switch { "SQLSERVER" => DatabaseType.SqlServer, "POSTGRES" => DatabaseType.Postgres, _ => DatabaseType.MySql };
        return new BankSettings(type, server, parts[2], parts[0], int.Parse(parts[1]), parts[3], parts[4], parts[5]);
    }

    private void Run(Action<Bank, BankSettings> test)
    {
        if (Settings() is not { } settings)
            return;
        var bank = new Bank(settings);
        bank.Open();
        bank.Open(); // a second start finds its tables
        test(bank, settings);
    }

    private static Credit Pay(string op, long character, long amount) => new(op, character, amount, "npc", "Wolf");
    private static string Op() => Guid.NewGuid().ToString("N");

    [Fact]
    public void Payments_add_up_and_are_never_paid_twice() => Run((bank, _) =>
    {
        Assert.Equal(0, bank.Balance(1));
        var batch = new[] { Pay("a", 1, 5), Pay("b", 1, 7), Pay("c", 2, 1) };
        Assert.Equal(12, bank.Pay(batch)[1]);
        Assert.Equal(12, bank.Pay(batch)[1]); // the reply was lost, so it was sent again
        Assert.Equal(13, bank.Pay([Pay("b", 1, 7), Pay("d", 1, 1)])[1]); // half of it is new
        Assert.Equal(1, bank.Balance(2));
        Assert.Equal(4, bank.History(0).Count);
        Assert.Equal(3, bank.History(1).Count);
        Assert.Equal(12, bank.Pay([Pay("A", 2, 11)])[2]); // IDs are case-sensitive
    });

    [Fact]
    public void Nobody_can_spend_more_than_they_have() => Run((bank, _) =>
    {
        bank.Pay([Pay(Op(), 1, 10)]);
        Assert.Equal("funds", Assert.Throws<BankException>(() => bank.Buy(Op(), 1, 11, "x")).Code);
        Assert.Equal("funds", Assert.Throws<BankException>(() => bank.Transfer(Op(), 1, 2, 11, "", "")).Code);
        Assert.Equal("funds", Assert.Throws<BankException>(() => bank.Buy(Op(), 99, 1, "never seen before")).Code);
        foreach (var amount in new[] { 0, -5, long.MinValue, long.MaxValue })
        {
            Assert.Equal("bad", Assert.Throws<BankException>(() => bank.Transfer(Op(), 1, 2, amount, "", "")).Code);
            Assert.Equal("bad", Assert.Throws<BankException>(() => bank.Buy(Op(), 1, amount, "")).Code);
            Assert.Equal("bad", Assert.Throws<BankException>(() => bank.Pay([Pay(Op(), 1, amount)])).Code);
        }
        Assert.Equal("bad", Assert.Throws<BankException>(() => bank.Transfer(Op(), 1, 1, 5, "", "")).Code);
        Assert.Equal(10, bank.Balance(1));
        Assert.Equal(0, bank.Balance(2));
        Assert.Single(bank.History(0)); // refused operations leave nothing behind
    });

    [Fact]
    public void Transfers_move_money_once() => Run((bank, _) =>
    {
        bank.Pay([Pay(Op(), 1, 10)]);
        Assert.Equal(6, bank.Transfer("t", 1, 2, 4, "to Two", "from One"));
        Assert.Equal(6, bank.Transfer("t", 1, 2, 4, "to Two", "from One"));
        Assert.Equal(4, bank.Balance(2));
        Assert.Equal(["paid"], bank.History(2).Select(entry => entry.Kind));
    });

    [Fact]
    public void Purchases_finish_or_refund_exactly_once() => Run((bank, _) =>
    {
        bank.Pay([Pay(Op(), 1, 100)]);
        Assert.Equal(70, bank.Buy("good", 1, 30, "iron"));
        Assert.Equal(70, bank.Buy("good", 1, 30, "iron"));
        bank.Finish("good", 1);
        Assert.Equal(0, bank.Refund("good", 1, "too late"));
        Assert.Equal(70, bank.Balance(1));

        bank.Buy("bad", 1, 20, "sword");
        Assert.Equal(new Purchase("bad", 1, 20, "sword"), Assert.Single(bank.Unfinished()));
        Assert.Equal(20, bank.Refund("bad", 1, "no room"));
        Assert.Equal(0, bank.Refund("bad", 1, "no room"));
        Assert.Equal(70, bank.Balance(1));
        Assert.Empty(bank.Unfinished());

        // Given up on before it arrived: a late copy must not take the money.
        Assert.Equal(0, bank.Refund("late", 1, "timed out"));
        Assert.Equal("cancelled", Assert.Throws<BankException>(() => bank.Buy("late", 1, 5, "x")).Code);
        Assert.Equal(70, bank.Balance(1));
    });

    [Fact]
    public void A_cancelled_transfer_never_happens_and_a_done_one_is_reported() => Run((bank, _) =>
    {
        bank.Pay([Pay(Op(), 1, 10)]);
        bank.Transfer("done", 1, 2, 4, "", "");
        Assert.True(bank.Cancel("done", 1, "no answer"));
        Assert.False(bank.Cancel("never", 1, "no answer"));
        Assert.False(bank.Cancel("never", 1, "no answer"));
        bank.Transfer("never", 1, 2, 4, "", ""); // the late copy
        Assert.Equal(6, bank.Balance(1));
        Assert.Equal(4, bank.Balance(2));
    });

    [Fact]
    public void Wiping_clears_only_this_server() => Run((bank, settings) =>
    {
        var other = new Bank(settings with { Server = settings.Server[..20] });
        bank.Pay([Pay(Op(), 1, 10)]);
        other.Pay([Pay(Op(), 1, 7)]);
        bank.Buy(Op(), 1, 3, "open");
        bank.Wipe();
        Assert.Equal(0, bank.Balance(1));
        Assert.Empty(bank.History(0));
        Assert.Empty(bank.Unfinished());
        Assert.Equal(7, other.Balance(1));
    });

    [Fact]
    public void Races_neither_make_nor_lose_money() => Run((bank, settings) =>
    {
        bank.Pay([Pay(Op(), 1, 50), Pay(Op(), 2, 50), Pay(Op(), 3, 50)]);
        var bought = 0;
        var ids = Enumerable.Range(0, 90).Select(_ => Op()).ToArray();
        Parallel.For(0, 180, new ParallelOptions { MaxDegreeOfParallelism = 8 }, i =>
        {
            var mine = new Bank(settings);
            var op = ids[i % 90]; // every operation is sent twice, often at the same moment
            for (;;)
                try
                {
                    if (i % 90 % 3 == 0) { mine.Buy(op, 1 + i % 90 / 3 % 3, 4, "race"); Interlocked.Increment(ref bought); }
                    else mine.Transfer(op, 1 + i % 90 % 3, 1 + (i % 90 + 1) % 3, 7, "", "");
                    return;
                }
                catch (BankException e) { Assert.Equal("funds", e.Code); return; }
                catch (System.Data.Common.DbException) { } // busy: the caller sends it again
        });
        var spent = bank.Unfinished().Sum(item => item.Amount);
        Assert.True(bought > 0);
        Assert.Equal(150, bank.Balance(1) + bank.Balance(2) + bank.Balance(3) + spent);
        Assert.All(new long[] { 1, 2, 3 }, id => Assert.True(bank.Balance(id) >= 0));
    });

    [Fact]
    public void Servers_are_kept_apart_and_text_is_kept_whole() => Run((bank, settings) =>
    {
        var other = new Bank(settings with { Server = settings.Server[..20] });
        const string text = "Ünïcode 剣 '; DROP TABLE cpsi_economy_balances; --";
        bank.Pay([new Credit("same", 1, 5, "npc", text)]);
        other.Pay([Pay("same", 1, 3)]);
        Assert.Equal(5, bank.Balance(1));
        Assert.Equal(3, other.Balance(1));
        Assert.Equal(text, Assert.Single(bank.History(1)).Detail);
        bank.Pay([new Credit(Op(), 1, 1, "npc", new string('剣', 500))]); // cut to fit, not refused
    });

    [Fact]
    public void Trimming_keeps_balances_and_recent_entries() => Run((bank, _) =>
    {
        bank.Pay([Pay(Op(), 1, 9)]);
        Assert.Equal(0, bank.Trim(1));
        Thread.Sleep(20);
        bank.Buy("open", 1, 2, "unfinished");
        Assert.Equal(1, bank.Trim(0));
        Assert.Equal(0, bank.Trim(0));
        Assert.Equal(7, bank.Balance(1));
        Assert.Single(bank.Unfinished());
    });

    [Fact]
    public void Errors_never_show_the_password()
    {
        if (Settings() is not { } settings)
            return;
        const string secret = "Sup3r-s3cret";
        var request = new JsonObject
        {
            ["do"] = "open", ["type"] = settings.Type.ToString().ToLowerInvariant(), ["server"] = "s", ["host"] = "127.0.0.1", ["port"] = 1,
            ["name"] = settings.Type == DatabaseType.Sqlite ? Path.Combine(Path.GetTempPath(), "no-such-folder", secret, "x.db") : "x",
            ["user"] = "u", ["password"] = secret,
        };
        var reply = JsonNode.Parse(Exports.Handle(request.ToJsonString()))!;
        Assert.False(reply["ok"]!.GetValue<bool>());
        Assert.Equal("down", reply["code"]!.GetValue<string>());
        Assert.DoesNotContain(secret, reply.ToJsonString());
    }
}

public sealed class SqliteTests() : BankTests("SQLITE");
public sealed class SqlServerTests() : BankTests("SQLSERVER");
public sealed class MySqlTests() : BankTests("MYSQL");
public sealed class MariaDbTests() : BankTests("MARIADB");
public sealed class PostgresTests() : BankTests("POSTGRES");
