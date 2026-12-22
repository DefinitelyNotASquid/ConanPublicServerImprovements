using MudBlazor;

namespace ConanRconAdmin.Components.Layout;

/// <summary>
/// Conan RCON Admin's own look, "Aether": glass panels over a night sky, spectral teal and amethyst with moonlit silver,
/// serif display headings. Dark only. The CSS (--cra-* in
/// css/app.css, the effects in css/admin.css) matches these.
/// </summary>
public static class Theme
{
    private static readonly string[] Sans = ["Segoe UI Variable Text", "Segoe UI", "Inter", "Arial", "sans-serif"];
    private static readonly string[] Display = ["Sitka Banner", "Sitka Heading", "Constantia", "Georgia", "serif"];

    public static MudTheme Create(string drawerWidth = "236px", string appbarHeight = "56px") => new()
    {
        PaletteDark = new PaletteDark
        {
            Primary = "#4fd8c4",
            PrimaryContrastText = "#04110f",
            Secondary = "#a493ff",
            SecondaryContrastText = "#0d0a24",
            Tertiary = "#cfdbe8",
            Surface = "#101722",
            Background = "#070a10",
            BackgroundGray = "#0c121b",
            AppbarText = "#e8eef5",
            AppbarBackground = "rgba(8, 12, 19, .72)",
            DrawerBackground = "rgba(8, 12, 19, .62)",
            DrawerIcon = "#96a8bb",
            DrawerText = "#ccd7e3",
            ActionDefault = "#96a8bb",
            ActionDisabled = "#96a8bb4d",
            ActionDisabledBackground = "#1a263380",
            TextPrimary = "#e8eef5",
            TextSecondary = "#96a8bb",
            TextDisabled = "#e8eef552",
            GrayLight = "#243245",
            GrayLighter = "#162130",
            Info = "#6fb2ff",
            Success = "#48d696",
            Warning = "#e9b45a",
            Error = "#f06262",
            LinesDefault = "#7ed6cd29",
            LinesInputs = "#7ed6cd57",
            TableLines = "#a0bedc17",
            TableHover = "#7ed6cd0f",
            Divider = "#7ed6cd29",
            OverlayLight = "#070a10cc",
            OverlayDark = "#03050899",
            White = "#ffffff",
            Black = "#030508",
        },
        LayoutProperties = new LayoutProperties
        {
            DefaultBorderRadius = "10px",
            DrawerWidthLeft = drawerWidth,
            AppbarHeight = appbarHeight
        },
        Typography = new Typography
        {
            Default = new DefaultTypography { FontFamily = Sans, FontSize = ".93rem", FontWeight = "400", LineHeight = "1.55" },
            H1 = new H1Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = ".02em" },
            H2 = new H2Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = ".02em" },
            H3 = new H3Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = ".015em" },
            H4 = new H4Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = ".015em" },
            H5 = new H5Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = "0" },
            H6 = new H6Typography { FontFamily = Display, FontWeight = "600", LetterSpacing = "0" },
            Button = new ButtonTypography { FontFamily = Sans, FontWeight = "600", TextTransform = "none", LetterSpacing = "0" }
        }
    };
}
