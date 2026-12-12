using Microsoft.UI.Xaml;

namespace Atrium.Settings;

public sealed partial class SettingsListTemplates : ResourceDictionary
{
    public SettingsListTemplates()
    {
        InitializeComponent();
    }

    // 列表在窗口显示后才创建各行，按每行实际加载时的语言更新文案。
    private void OnLocalizeTemplate(object sender, RoutedEventArgs e)
    {
        if (sender is DependencyObject root) Loc.Localize(root);
    }
}
