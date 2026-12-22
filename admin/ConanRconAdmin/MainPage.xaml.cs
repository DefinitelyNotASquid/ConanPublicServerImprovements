namespace ConanRconAdmin;

public partial class MainPage : ContentPage
{
    public MainPage(string? startPath = null)
    {
        InitializeComponent();
        if (startPath is not null)
            blazorWebView.StartPath = startPath;
    }
}
