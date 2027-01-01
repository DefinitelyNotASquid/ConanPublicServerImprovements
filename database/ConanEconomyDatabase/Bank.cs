using System.Data.Common;
using Microsoft.Data.SqlClient;
using Microsoft.Data.Sqlite;
using MySqlConnector;
using Npgsql;

namespace ConanEconomyDatabase;

public enum DatabaseType { Sqlite, SqlServer, MySql, Postgres }

/// <param name="Name">The database name, or the file for SQLite.</param>
/// <param name="Options">Extra connection string options, for example TrustServerCertificate=true.</param>
/// <param name="Server">Keeps several game servers apart in one database.</param>
public sealed record BankSettings(DatabaseType Type, string Server, string Name, string Host = "", int Port = 0,
    string User = "", string Password = "", string Options = "");

/// <summary>A payment to one character. <paramref name="Op"/> is unique to it: sent twice, it still pays once.</summary>
public sealed record Credit(string Op, long Character, long Amount, string Kind, string Detail);

public sealed record Entry(long AtMs, long Character, string Kind, long Amount, string Detail);

public sealed record Purchase(string Op, long Character, long Amount, string Detail);

/// <summary>A request that can't be done, as opposed to a database that can't be reached.</summary>
public sealed class BankException(string code, string message) : Exception(message)
{
    /// <summary>funds, cancelled or bad.</summary>
    public string Code { get; } = code;
}

/// <summary>
/// Balances per character and server. Each change writes an entry (the history) and moves the balance in one
/// transaction. The entry's key is the operation's ID, so an operation retried after a lost connection does nothing
/// the second time.
/// </summary>
public sealed class Bank
{
    private const int Done = 0, Pending = 1, Refunded = 2, Cancelled = 3;
    public const long MaxAmount = 1_000_000_000_000;

    private readonly BankSettings _settings;
    private readonly string _connectionString;
    private readonly DbProviderFactory _factory;

    static Bank()
    {
        AppContext.SetSwitch("Switch.Microsoft.Data.SqlClient.UseManagedNetworkingOnWindows", true);
        SQLitePCL.Batteries_V2.Init();
    }

    public Bank(BankSettings settings)
    {
        if (settings.Server.Length is 0 or > 64)
            throw new BankException("bad", "the server ID must be 1 to 64 characters");
        if (settings.Name.Length == 0)
            throw new BankException("bad", "the database name is empty");
        _settings = settings;
        (_factory, _connectionString) = Connection(settings);
    }

    private static (DbProviderFactory, string) Connection(BankSettings s)
    {
        // The owner's extra options go first, so they can't be used to redirect the named settings by accident.
        switch (s.Type)
        {
            case DatabaseType.Sqlite:
                return (SqliteFactory.Instance, new SqliteConnectionStringBuilder(s.Options) { DataSource = s.Name, DefaultTimeout = 5 }.ToString());
            case DatabaseType.SqlServer:
                var sql = new SqlConnectionStringBuilder(s.Options)
                {
                    DataSource = s.Port > 0 ? $"{s.Host},{s.Port}" : s.Host, InitialCatalog = s.Name,
                    ConnectTimeout = 5, CommandTimeout = 10, ApplicationName = "ConanEconomy",
                };
                if (s.User.Length > 0)
                    (sql.UserID, sql.Password) = (s.User, s.Password);
                else
                    sql.IntegratedSecurity = true;
                return (SqlClientFactory.Instance, sql.ToString());
            case DatabaseType.MySql:
                return (MySqlConnectorFactory.Instance, new MySqlConnectionStringBuilder(s.Options)
                {
                    Server = s.Host, Port = s.Port > 0 ? (uint)s.Port : 3306, Database = s.Name, UserID = s.User, Password = s.Password,
                    ConnectionTimeout = 5, DefaultCommandTimeout = 10,
                    UseAffectedRows = true, // an insert that changed nothing must report 0
                }.ToString());
            default:
                return (NpgsqlFactory.Instance, new NpgsqlConnectionStringBuilder(s.Options)
                {
                    Host = s.Host, Port = s.Port > 0 ? s.Port : 5432, Database = s.Name, Username = s.User, Password = s.Password,
                    Timeout = 5, CommandTimeout = 10,
                }.ToString());
        }
    }

    // ---- Operations ----

    /// <summary>Creates the tables if they aren't there. Returns the database server's version.</summary>
    public string Open()
    {
        using var connection = Connect();
        foreach (var sql in Schema())
        {
            using var command = connection.CreateCommand();
            command.CommandText = sql;
            command.ExecuteNonQuery();
        }
        return connection.ServerVersion;
    }

    public long Balance(long character) => Work(work => work.Balance(character));

    /// <summary>Pays characters; all of them or none. Returns each one's balance.</summary>
    public IReadOnlyDictionary<long, long> Pay(IReadOnlyList<Credit> credits)
    {
        foreach (var credit in credits)
            CheckAmount(credit.Amount);
        return Work(work =>
        {
            // Always in the same order, so two servers' payments can't wait on each other.
            foreach (var credit in credits.OrderBy(credit => credit.Character))
                if (work.AddEntry(credit.Op, credit.Character, credit.Kind, credit.Amount, credit.Detail, Done))
                    work.Move(credit.Character, credit.Amount);
            return credits.Select(credit => credit.Character).Distinct().ToDictionary(id => id, work.Balance);
        });
    }

    /// <summary>One player pays another. Returns the payer's balance.</summary>
    public long Transfer(string op, long from, long to, long amount, string fromDetail, string toDetail)
    {
        CheckAmount(amount);
        if (from == to)
            throw new BankException("bad", "a player can't pay themselves");
        return Work(work =>
        {
            if (work.AddEntry(op, from, "pay", -amount, fromDetail, Done))
            {
                work.AddEntry(op, to, "paid", amount, toDetail, Done);
                foreach (var (id, change) in new[] { (from, -amount), (to, amount) }.OrderBy(move => move.Item1))
                    work.Move(id, change);
            }
            return work.Balance(from);
        });
    }

    /// <summary>Takes the price. The purchase stays pending until <see cref="Finish"/> or <see cref="Refund"/>.</summary>
    public long Buy(string op, long character, long price, string detail)
    {
        CheckAmount(price);
        return Work(work =>
        {
            if (work.AddEntry(op, character, "buy", -price, detail, Pending))
                work.Move(character, -price);
            else if (work.State(op, character) is Refunded or Cancelled)
                throw new BankException("cancelled", "that purchase was already cancelled");
            return work.Balance(character);
        });
    }

    /// <summary>The goods arrived.</summary>
    public void Finish(string op, long character) => Work(work => work.ChangeState(op, character, Pending, Done));

    /// <summary>
    /// The goods didn't arrive: gives the money back, once. If the purchase never reached the database it is marked
    /// cancelled, so a late copy of it can't take the money afterwards. Returns what was given back.
    /// </summary>
    public long Refund(string op, long character, string detail) => Work(work =>
    {
        if (work.AddEntry(op, character, "cancelled", 0, detail, Cancelled) || !work.ChangeState(op, character, Pending, Refunded))
            return 0;
        var price = -work.Amount(op, character);
        work.AddEntry(op + "-r", character, "refund", price, detail, Done);
        work.Move(character, price);
        return price;
    });

    /// <summary>
    /// For a transfer whose answer never came: stops it from happening later. True when it already had.
    /// </summary>
    public bool Cancel(string op, long character, string detail) => Work(work =>
        !work.AddEntry(op, character, "cancelled", 0, detail, Cancelled) && work.State(op, character) != Cancelled);

    /// <summary>Deletes this game server's balances and history, for after its world was wiped.</summary>
    public void Wipe() => Work(work =>
        work.Run("DELETE FROM cpsi_economy_entries WHERE server_id = @server") +
        work.Run("DELETE FROM cpsi_economy_balances WHERE server_id = @server"));

    /// <summary>Purchases that were paid for but never finished or refunded, for example because the server stopped.</summary>
    public IReadOnlyList<Purchase> Unfinished() => Work(work => work.Read(
        "SELECT op_id, character_id, amount, detail FROM cpsi_economy_entries WHERE server_id = @server AND state = 1 ORDER BY at_ms",
        row => new Purchase(row.GetString(0), row.GetInt64(1), -row.GetInt64(2), row.GetString(3))));

    /// <summary>Newest first; character 0 is everyone.</summary>
    public IReadOnlyList<Entry> History(long character, int limit = 50) => Work(work => work.Read(
        $"SELECT {(_settings.Type == DatabaseType.SqlServer ? $"TOP {limit} " : "")}at_ms, character_id, kind, amount, detail FROM cpsi_economy_entries " +
        $"WHERE server_id = @server AND kind <> 'cancelled'{(character == 0 ? "" : " AND character_id = @character")} " +
        $"ORDER BY at_ms DESC, op_id DESC{(_settings.Type == DatabaseType.SqlServer ? "" : $" LIMIT {limit}")}",
        row => new Entry(row.GetInt64(0), row.GetInt64(1), row.GetString(2), row.GetInt64(3), row.GetString(4)),
        character == 0 ? [] : [("@character", character)]));

    /// <summary>
    /// Deletes entries older than that, at most a day's worth per call so it never holds the table for long. Balances
    /// and unfinished purchases stay. Returns how many went.
    /// </summary>
    public int Trim(int days) => Work(work =>
    {
        var cutoff = Now() - days * 86_400_000L;
        var oldest = work.Scalar("SELECT MIN(at_ms) FROM cpsi_economy_entries WHERE server_id = @server AND state <> 1");
        return oldest is null or DBNull ? 0 : work.Run(
            "DELETE FROM cpsi_economy_entries WHERE server_id = @server AND state <> 1 AND at_ms < @before",
            ("@before", Math.Min(cutoff, Convert.ToInt64(oldest) + 86_400_000L)));
    });

    /// <summary>A database error in words that never include the password.</summary>
    public string Describe(Exception error) =>
        _settings.Password.Length > 0 ? error.Message.Replace(_settings.Password, "***") : error.Message;

    // ---- Plumbing ----

    private static void CheckAmount(long amount)
    {
        if (amount is < 1 or > MaxAmount)
            throw new BankException("bad", "the amount must be 1 or more");
    }

    private static long Now() => DateTimeOffset.UtcNow.ToUnixTimeMilliseconds();

    private DbConnection Connect()
    {
        var connection = _factory.CreateConnection()!;
        connection.ConnectionString = _connectionString;
        try { connection.Open(); }
        catch { connection.Dispose(); throw; }
        return connection;
    }

    // Retrying is always safe, whether or not the first try was saved: see AddEntry.
    private T Work<T>(Func<Transaction, T> action)
    {
        for (var attempt = 1;; attempt++)
            try
            {
                using var connection = Connect();
                using var transaction = connection.BeginTransaction();
                var result = action(new Transaction(this, connection, transaction));
                transaction.Commit();
                return result;
            }
            catch (DbException) when (attempt < 4) { Thread.Sleep(attempt * 40 + Random.Shared.Next(40)); }
    }

    private sealed class Transaction(Bank bank, DbConnection connection, DbTransaction transaction)
    {
        private DbCommand Command(string sql, (string Name, object Value)[] values)
        {
            var command = connection.CreateCommand();
            command.Transaction = transaction;
            command.CommandText = sql;
            foreach (var (name, value) in values.Append(("@server", bank._settings.Server)))
            {
                var parameter = command.CreateParameter();
                parameter.ParameterName = name;
                parameter.Value = value;
                command.Parameters.Add(parameter);
            }
            return command;
        }

        public int Run(string sql, params (string, object)[] values)
        {
            using var command = Command(sql, values);
            return command.ExecuteNonQuery();
        }

        public object? Scalar(string sql, params (string, object)[] values)
        {
            using var command = Command(sql, values);
            return command.ExecuteScalar();
        }

        public List<T> Read<T>(string sql, Func<DbDataReader, T> read, params (string, object)[] values)
        {
            using var command = Command(sql, values);
            using var reader = command.ExecuteReader();
            var rows = new List<T>();
            while (reader.Read())
                rows.Add(read(reader));
            return rows;
        }

        // Inserts unless the key is taken, without an error (Postgres would abandon the whole transaction).
        private bool InsertNew(string table, string key, string columns, params (string, object)[] values)
        {
            var parameters = string.Join(", ", columns.Split(", ").Select(column => "@" + column));
            columns = "server_id, " + columns;
            parameters = "@server, " + parameters;
            return Run(bank._settings.Type switch
            {
                DatabaseType.Sqlite => $"INSERT OR IGNORE INTO {table}({columns}) VALUES ({parameters})",
                DatabaseType.Postgres => $"INSERT INTO {table}({columns}) VALUES ({parameters}) ON CONFLICT DO NOTHING",
                DatabaseType.MySql => $"INSERT INTO {table}({columns}) VALUES ({parameters}) ON DUPLICATE KEY UPDATE server_id = {table}.server_id",
                _ => $"INSERT INTO {table}({columns}) SELECT {parameters} WHERE NOT EXISTS " +
                     $"(SELECT 1 FROM {table} WITH (UPDLOCK, HOLDLOCK) WHERE server_id = @server AND {key})",
            }, values) == 1;
        }

        /// <summary>False when this operation is already recorded, so its money has already moved.</summary>
        public bool AddEntry(string op, long character, string kind, long amount, string detail, int state) =>
            InsertNew("cpsi_economy_entries", "op_id = @op_id AND character_id = @character_id",
                "op_id, character_id, at_ms, kind, amount, detail, state",
                ("@op_id", op), ("@character_id", character), ("@at_ms", Now()), ("@kind", kind), ("@amount", amount),
                ("@detail", detail.Length > 200 ? detail[..200] : detail), ("@state", state));

        public void Move(long character, long change)
        {
            InsertNew("cpsi_economy_balances", "character_id = @character_id", "character_id, balance", ("@character_id", character), ("@balance", 0L));
            if (Run("UPDATE cpsi_economy_balances SET balance = balance + @change WHERE server_id = @server AND character_id = @character " +
                    "AND balance + @change >= 0", ("@change", change), ("@character", character)) != 1)
                throw new BankException("funds", "not enough money");
        }

        public long Balance(long character) => Scalar(
            "SELECT balance FROM cpsi_economy_balances WHERE server_id = @server AND character_id = @character",
            ("@character", character)) is { } value and not DBNull ? Convert.ToInt64(value) : 0;

        private const string OneEntry = "WHERE server_id = @server AND op_id = @op AND character_id = @character";

        public int State(string op, long character) =>
            Convert.ToInt32(Scalar($"SELECT state FROM cpsi_economy_entries {OneEntry}", ("@op", op), ("@character", character)));

        public long Amount(string op, long character) =>
            Convert.ToInt64(Scalar($"SELECT amount FROM cpsi_economy_entries {OneEntry}", ("@op", op), ("@character", character)));

        public bool ChangeState(string op, long character, int from, int to) =>
            Run($"UPDATE cpsi_economy_entries SET state = @to {OneEntry} AND state = @from",
                ("@to", to), ("@from", from), ("@op", op), ("@character", character)) == 1;
    }

    private IEnumerable<string> Schema()
    {
        const string balances = "cpsi_economy_balances", entries = "cpsi_economy_entries";
        string text(int length) => _settings.Type switch
        {
            DatabaseType.SqlServer => $"NVARCHAR({length})",
            // Exact matches: MySQL's usual collations treat 'a' and 'A' as the same key.
            DatabaseType.MySql => $"VARCHAR({length}) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin",
            _ => $"VARCHAR({length})",
        };
        var balanceColumns = $"server_id {text(64)} NOT NULL, character_id BIGINT NOT NULL, balance BIGINT NOT NULL, PRIMARY KEY (server_id, character_id)";
        var entryColumns = $"server_id {text(64)} NOT NULL, op_id {text(64)} NOT NULL, character_id BIGINT NOT NULL, at_ms BIGINT NOT NULL, " +
                           $"kind {text(16)} NOT NULL, amount BIGINT NOT NULL, detail {text(200)} NOT NULL, state INT NOT NULL, " +
                           "PRIMARY KEY (server_id, op_id, character_id)";
        const string byTime = "cpsi_economy_by_time", byCharacter = "cpsi_economy_by_character";
        switch (_settings.Type)
        {
            case DatabaseType.SqlServer:
                yield return $"IF OBJECT_ID(N'{balances}', N'U') IS NULL CREATE TABLE {balances}({balanceColumns})";
                yield return $"IF OBJECT_ID(N'{entries}', N'U') IS NULL CREATE TABLE {entries}({entryColumns}, " +
                             $"INDEX {byTime} (server_id, at_ms), INDEX {byCharacter} (server_id, character_id, at_ms))";
                break;
            case DatabaseType.MySql:
                yield return $"CREATE TABLE IF NOT EXISTS {balances}({balanceColumns}) ENGINE=InnoDB";
                yield return $"CREATE TABLE IF NOT EXISTS {entries}({entryColumns}, " +
                             $"INDEX {byTime} (server_id, at_ms), INDEX {byCharacter} (server_id, character_id, at_ms)) ENGINE=InnoDB";
                break;
            default:
                yield return $"CREATE TABLE IF NOT EXISTS {balances}({balanceColumns})";
                yield return $"CREATE TABLE IF NOT EXISTS {entries}({entryColumns})";
                yield return $"CREATE INDEX IF NOT EXISTS {byTime} ON {entries}(server_id, at_ms)";
                yield return $"CREATE INDEX IF NOT EXISTS {byCharacter} ON {entries}(server_id, character_id, at_ms)";
                break;
        }
    }
}
