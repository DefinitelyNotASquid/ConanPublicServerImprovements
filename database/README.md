# Economy database

`ConanEconomyDatabase.dll` keeps players' balances in SQLite, SQL Server, MySQL/MariaDB or Postgres, for servers
that want an account balance instead of coins. It goes next to winmm.dll, which loads it when `[Economy]` has
`Currency=account`; the connection is set under `[Database]` in the ini. Only `src/Account.inl` calls it.

- Build: `.\build.ps1` (.NET 10 SDK and Visual Studio's "Desktop development with C++").
- Test: `dotnet test ConanEconomyDatabase.Tests`. SQLite always runs; `BankTests.cs` says how to add the others.
