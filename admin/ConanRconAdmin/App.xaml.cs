namespace ConanRconAdmin;

public partial class App : Application
{
    public App()
    {
        InitializeComponent();
    }

    protected override Window CreateWindow(IActivationState? activationState) =>
        new(new MainPage()) { Title = "Conan RCON Admin", Width = 1440, Height = 900 };

    /// <summary>Opens a page of the app in a window of its own (the map's pop-out).</summary>
    public static void OpenWindow(string path, string title) =>
        Current?.OpenWindow(new Window(new MainPage(path)) { Title = title, Width = 1100, Height = 900 });
}
