# Economy database (in progress)

`ConanEconomyDatabase.dll` will keep players' balances in SQLite, SQL Server, MySQL/MariaDB or Postgres, for servers
that want an account balance instead of coins. **It isn't connected to winmm.dll yet and isn't in the release zip.**

- Build: `.\build.ps1` (.NET 10 SDK and Visual Studio's "Desktop development with C++").
- Test: `dotnet test ConanEconomyDatabase.Tests`. SQLite always runs; `BankTests.cs` says how to add the others.
