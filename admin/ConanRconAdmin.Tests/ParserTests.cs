using ConanRconAdmin.Core.Admin;
using ConanRconAdmin.Core.Parsing;

namespace ConanRconAdmin.Tests;

public sealed class ParserTests
{
    [Fact]
    public void SqlTable_reads_header_and_rows()
    {
        var table = SqlTable.Parse("    id |  char_name |  level |\n#0 143 |         Yo |      3 |\n#1 144 | Two Words |     60 |");
        Assert.Equal(["id", "char_name", "level"], table.Columns);
        Assert.Equal(2, table.Rows.Count);
        Assert.Equal(["144", "Two Words", "60"], table.Rows[1]);
    }

    [Fact]
    public void SqlTable_empty_result_has_no_rows()
    {
        Assert.Empty(SqlTable.Parse("   r |\n").Rows);
        Assert.Empty(SqlTable.Parse("Successfully executed: sql SELECT 1 WHERE 0").Rows);
    }

    [Fact]
    public void SqlTable_error_text_throws()
    {
        Assert.Throws<SqlException>(() => SqlTable.Parse("near \"SELEC\": syntax error"));
    }

    [Fact]
    public void Hex_decodes_utf8()
    {
        Assert.Equal("Hé", Hex.Text("48C3A9"));
        Assert.Equal("", Hex.Text(""));
        Assert.Equal("", Hex.Text("ABC"));
    }

    [Fact]
    public void Text_literal_is_hex_and_round_trips()
    {
        Assert.Equal("CAST(X'4127422227' AS TEXT)", ServerAdmin.Text("A'B\"'"));
    }

    [Fact]
    public void ListPlayers_reads_rows_and_header()
    {
        const string raw = "Idx | Char name | Player name | User ID | Platform ID | Platform Name\n" +
                           "0 | Yo | Mid 90's Mariah Car#37032 | A-1BCDEF | 76561198000000000 | Steam\n";
        var players = ListPlayersParser.Parse(raw);
        var player = Assert.Single(players);
        Assert.Equal("Mid 90's Mariah Car#37032", player.AccountName);
        Assert.Equal("A-1BCDEF", player.UserId);
        Assert.Empty(ListPlayersParser.Parse("Idx | Char name | Player name | User ID | Platform ID | Platform Name\n"));
    }

    [Fact]
    public void BanList_takes_platform_ids()
    {
        Assert.Equal(["76561198000000001", "76561198000000002"],
            BanListParser.Parse("Banned:\n76561198000000001\n76561198000000002 reason\nSuccessfully executed: listbans"));
    }

    [Fact]
    public void ItemCatalog_knows_stone()
    {
        Assert.Equal("Stone", ItemCatalog.Name(10001));
        Assert.Contains(ItemCatalog.Search("Stygian Raider Bracers"), item => item.Id == 52423);
    }

    [Fact]
    public void Shop_reads_items_settings_and_history()
    {
        static System.Text.Json.Nodes.JsonObject Json(string text) => System.Text.Json.Nodes.JsonNode.Parse(text)!.AsObject();
        var shop = ShopState.Parse(
            Json("""{"open":true,"currency":"Bronze Coins","items":[{"key":"stone","name":"Stone Pile","onSale":false,"price":20,"quantity":100,"templateId":10001}]}"""),
            Json("""{"state":"on","settings":{"npckill":"2"},"database":{"installed":true,"up":false,"detail":"not available","unsent":3}}"""));
        Assert.True(shop.Open);
        Assert.Equal(new ShopEntry("stone", "Stone Pile", 10001, 100, 20, false), Assert.Single(shop.Items));
        Assert.Equal("2", shop.Setting("npckill"));
        Assert.Equal("", shop.Setting("missing"));
        Assert.Equal(new EconomyDatabase(true, false, "not available", 3), shop.Database);
        Assert.Null(ShopState.Parse(Json("{}"), Json("{}")).Database);
        Assert.Equal(new EconomyEntry("2026-12-31 12:24:21", 143, "buy", -20, "100 x Stone Pile"),
            Assert.Single(ShopState.ParseHistory(Json("""{"entries":[{"at":"2026-12-31 12:24:21","characterId":"143","kind":"buy","coins":-20,"detail":"100 x Stone Pile"}]}"""))));
        Assert.Empty(ShopState.Parse(Json("{}"), Json("{}")).Items);
    }
}
