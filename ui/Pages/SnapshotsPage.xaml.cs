using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Data;
using System.Windows.Media;
using System.Windows.Threading;
using CloudRedirect.Converters;
using CloudRedirect.Resources;
using CloudRedirect.Services;
using Wpf.Ui.Controls;
using Button = Wpf.Ui.Controls.Button;
using MessageBox = Wpf.Ui.Controls.MessageBox;
using MessageBoxResult = Wpf.Ui.Controls.MessageBoxResult;
using TextBlock = System.Windows.Controls.TextBlock;
using TextBox = Wpf.Ui.Controls.TextBox;

namespace CloudRedirect.Pages;

/// <summary>
/// Save snapshots: every game with CloudRedirect saves or snapshots, one
/// game's snapshots, and take / delete / restore. Everything goes through the
/// native CLI (see <see cref="SnapshotClient"/>).
/// </summary>
public partial class SnapshotsPage : Page, INotifyPropertyChanged
{
    /// <summary>True while a restore runs; MainWindow asks before closing.</summary>
    public static bool RestoreRunning { get; private set; }

    public event PropertyChangedEventHandler? PropertyChanged;

    private readonly List<GameEntry> _games = new();
    private ListCollectionView? _gamesView;
    private GameEntry? _selected;
    private string? _cloudRoot;
    private string _provider = "local";

    private int _appsGen;        // drops superseded game-list refreshes
    private int _listGen;        // same, for one game's snapshot list
    private bool _appsLoading;
    private bool _mutating;      // a create / delete / restore / preview is running

    private bool _keepLoading;
    private readonly DispatcherTimer _keepSaveTimer;

    /// <summary>Restore and delete buttons bind to this.</summary>
    public bool CanAct => !_mutating;

    public SnapshotsPage()
    {
        InitializeComponent();
        DataContext = this;

        _keepSaveTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(700) };
        _keepSaveTimer.Tick += async (_, _) =>
        {
            _keepSaveTimer.Stop();
            await SaveKeepAsync();
        };
        KeepBox.ValueChanged += (_, _) =>
        {
            if (_keepLoading) return;
            _keepSaveTimer.Stop();
            _keepSaveTimer.Start();
        };
        KeepBox.LostFocus += async (_, _) =>
        {
            if (!_keepSaveTimer.IsEnabled) return;
            _keepSaveTimer.Stop();
            await SaveKeepAsync();
        };

        Loaded += async (_, _) =>
        {
            try
            {
                LoadKeep();
                await RefreshAllAsync();
            }
            catch { }
        };
        Unloaded += async (_, _) =>
        {
            // Navigating away mid-edit still saves the setting.
            if (!_keepSaveTimer.IsEnabled) return;
            _keepSaveTimer.Stop();
            await SaveKeepAsync();
        };
    }

    // ── Retention setting ───────────────────────────────────────────────

    private void LoadKeep()
    {
        _keepLoading = true;
        try { KeepBox.Value = SnapshotClient.ReadKeep(); }
        finally { _keepLoading = false; }
    }

    private async Task SaveKeepAsync()
    {
        var value = KeepBox.Value;
        if (value == null || double.IsNaN(value.Value)) return;
        int keep = (int)Math.Round(Math.Clamp(value.Value, 0, SnapshotClient.MaxKeep));
        try
        {
            await Task.Run(() => SnapshotClient.SaveKeep(keep));
        }
        catch (Exception ex)
        {
            await Dialog.ShowErrorAsync(S.Get("Common_Error"), S.Format("Snapshots_KeepSaveFailed", ex.Message));
            LoadKeep();
        }
    }

    // ── Game list ───────────────────────────────────────────────────────

    private async Task RefreshAllAsync()
    {
        int gen = ++_appsGen;
        SetAppsLoading(true);
        AppsErrorBar.IsOpen = false;
        try
        {
            await RefreshAllCoreAsync(gen);
        }
        catch (Exception ex)
        {
            if (gen == _appsGen) ShowAppsError(S.Format("Snapshots_LoadFailed", ex.Message));
        }
        finally
        {
            if (gen == _appsGen)
            {
                SetAppsLoading(false);
                RebuildGameList();
                foreach (var g in _games) g.Notify();
            }
        }
        if (gen == _appsGen) await ResolveNamesAsync(gen);
    }

    private async Task RefreshAllCoreAsync(int gen)
    {
        var scan = await Task.Run(() =>
        {
            var root = SnapshotClient.GetCloudRoot();
            if (root == null) return (Root: (string?)null, Provider: "local", Managed: new List<(string, uint)>(), Accounts: new List<string>());
            var accounts = SnapshotClient.FindAccounts(root);
            var managed = new List<(string, uint)>();
            foreach (var a in accounts)
                foreach (var app in SnapshotClient.FindManagedApps(root, a))
                    managed.Add((a, app));
            return (Root: (string?)root, Provider: SnapshotClient.GetProvider(), Managed: managed, Accounts: accounts);
        });
        if (gen != _appsGen) return;

        if (scan.Root == null)
        {
            _cloudRoot = null;
            _games.Clear();
            ShowAppsError(S.Get("Snapshots_SteamNotFound"));
            return;
        }
        _cloudRoot = scan.Root;
        _provider = scan.Provider;

        // Keep names already resolved; start from the games CloudRedirect manages.
        var oldByKey = _games.ToDictionary(g => g.Key);
        var byKey = new Dictionary<string, GameEntry>();
        GameEntry Add(string account, uint appId)
        {
            var key = GameEntry.MakeKey(account, appId);
            if (byKey.TryGetValue(key, out var g)) return g;
            g = oldByKey.TryGetValue(key, out var old) ? old : new GameEntry(account, appId);
            g.ResetCounts();
            g.AppsLoading = true;
            byKey[key] = g;
            return g;
        }
        foreach (var (account, appId) in scan.Managed) Add(account, appId);

        void Publish()
        {
            bool multipleAccounts = byKey.Values.Select(g => g.AccountId).Distinct().Count() > 1;
            _games.Clear();
            foreach (var g in byKey.Values)
            {
                g.ShowAccount = multipleAccounts;
                _games.Add(g);
            }
            SortGames();
            RebuildGameList();
            foreach (var g in _games) g.Notify();
            if (_selected != null)
            {
                var current = _games.FirstOrDefault(g => g.Key == _selected.Key);
                if (current != null) _selected = current;
                UpdateDetailHeader();
            }
        }

        // Show the managed games right away; snapshot counts follow.
        Publish();

        // Then every game that has snapshots, one CLI call per account.
        var results = await Task.WhenAll(scan.Accounts.Select(a => SnapshotClient.ListAppsAsync(a, scan.Root)));
        if (gen != _appsGen) return;

        string? firstError = null;
        for (int i = 0; i < results.Length; i++)
        {
            var (apps, error) = results[i];
            if (error != null)
            {
                firstError ??= error;
                continue;
            }
            foreach (var g in byKey.Values.Where(g => g.AccountId == scan.Accounts[i]))
                g.SnapshotsKnown = true;
            foreach (var a in apps)
            {
                var g = Add(a.AccountId, a.AppId);
                g.SnapshotsKnown = true;
                g.Count = a.Count;
                g.LatestCreated = a.LatestCreated;
                g.DiskBytes = a.DiskBytes;
            }
        }

        if (firstError != null) ShowAppsError(S.Format("Snapshots_LoadFailed", firstError));
        Publish();
    }

    private async Task ResolveNamesAsync(int gen)
    {
        try
        {
            var ids = _games.Where(g => g.Name == null).Select(g => g.AppId).Distinct().ToList();
            if (ids.Count == 0) return;
            var info = await SteamStoreClient.Shared.GetAppInfoAsync(ids);
            if (gen != _appsGen) return;
            foreach (var g in _games)
            {
                if (info.TryGetValue(g.AppId, out var i))
                {
                    if (!string.IsNullOrEmpty(i.Name)) g.Name = i.Name;
                    g.HeaderUrl = i.HeaderUrl;
                    g.Notify();
                }
            }
            SortGames();
            _gamesView?.Refresh();
            if (_selected != null) UpdateDetailHeader();
        }
        catch
        {
            // Store lookup failure is non-fatal; cards still show app IDs.
        }
    }

    // Games with snapshots first, most recent first; then by name.
    private void SortGames()
    {
        var sorted = _games
            .OrderByDescending(g => g.Count > 0)
            .ThenByDescending(g => g.LatestCreated)
            .ThenBy(g => g.DisplayName, StringComparer.CurrentCultureIgnoreCase)
            .ToList();
        _games.Clear();
        _games.AddRange(sorted);
    }

    private void RebuildGameList()
    {
        if (_gamesView == null || !ReferenceEquals(_gamesView.SourceCollection, _games))
        {
            _gamesView = (ListCollectionView)CollectionViewSource.GetDefaultView(_games);
            _gamesView.Filter = GameFilter;
            GameList.ItemsSource = _gamesView;
        }
        else
        {
            _gamesView.Refresh();
        }
        UpdateGamesEmptyText();
        UpdateSummary();
    }

    private bool GameFilter(object item)
    {
        var query = SearchBox?.Text?.Trim() ?? "";
        if (query.Length == 0) return true;
        return item is GameEntry g &&
               (g.DisplayName.Contains(query, StringComparison.CurrentCultureIgnoreCase) ||
                g.AppId.ToString().Contains(query, StringComparison.Ordinal));
    }

    private void UpdateGamesEmptyText()
    {
        string? text = null;
        if (_games.Count == 0 && !_appsLoading && _cloudRoot != null)
            text = S.Get("Snapshots_NoGames");
        else if (_games.Count > 0 && _gamesView != null && _gamesView.Count == 0)
            text = S.Format("Snapshots_NoMatch", SearchBox.Text.Trim());
        GamesEmptyText.Text = text ?? "";
        GamesEmptyText.Visibility = text != null ? Visibility.Visible : Visibility.Collapsed;
    }

    private void UpdateSummary()
    {
        var parts = new List<string> { Plural(_games.Count, "Snapshots_GamesOne", "Snapshots_GamesMany") };
        if (_games.Any(g => g.SnapshotsKnown))
        {
            parts.Add(Plural(_games.Sum(g => g.Count), "Snapshots_CountOne", "Snapshots_CountMany"));
            parts.Add(S.Format("Snapshots_OnDisk", FileUtils.FormatSize(_games.Sum(g => g.DiskBytes))));
        }
        SummaryText.Text = string.Join("  ·  ", parts);
    }

    private void SetAppsLoading(bool loading)
    {
        _appsLoading = loading;
        AppsLoadingRing.Visibility = loading ? Visibility.Visible : Visibility.Collapsed;
        RefreshAppsButton.IsEnabled = !loading;
        foreach (var g in _games) g.AppsLoading = loading;
    }

    private void ShowAppsError(string message)
    {
        AppsErrorBar.Message = message;
        AppsErrorBar.IsOpen = true;
    }

    private void SearchBox_TextChanged(object sender, TextChangedEventArgs e)
    {
        _gamesView?.Refresh();
        UpdateGamesEmptyText();
    }

    private async void RefreshApps_Click(object sender, RoutedEventArgs e)
    {
        try { await RefreshAllAsync(); }
        catch { }
    }

    private async void OpenGame_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.DataContext is not GameEntry game) return;
        _selected = game;
        GameListPanel.Visibility = Visibility.Collapsed;
        DetailPanel.Visibility = Visibility.Visible;
        ScrollPageToTop();
        DetailBanner.IsOpen = false;
        SnapshotList.ItemsSource = null;
        UpdateDetailHeader();
        try { await LoadSnapshotsAsync(); }
        catch { }
    }

    private void Back_Click(object sender, RoutedEventArgs e)
    {
        _selected = null;
        _listGen++;
        DetailPanel.Visibility = Visibility.Collapsed;
        GameListPanel.Visibility = Visibility.Visible;
        ScrollPageToTop();
        _gamesView?.Refresh();
        UpdateSummary();
    }

    // ── One game's snapshots ────────────────────────────────────────────

    private int? _listedCount;

    private async Task LoadSnapshotsAsync()
    {
        var game = _selected;
        if (game == null || _cloudRoot == null) return;
        int gen = ++_listGen;

        SnapshotsLoadingPanel.Visibility = SnapshotList.Items.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        SnapshotsEmptyText.Visibility = Visibility.Collapsed;
        RefreshSnapshotsButton.IsEnabled = false;

        var (list, diskBytes, error) = await SnapshotClient.ListAsync(game.AccountId, game.AppId, _cloudRoot);
        if (gen != _listGen || !ReferenceEquals(_selected, game)) return;

        SnapshotsLoadingPanel.Visibility = Visibility.Collapsed;
        RefreshSnapshotsButton.IsEnabled = true;

        if (error != null)
        {
            _listedCount = null;
            SnapshotList.ItemsSource = null;
            ShowBanner(S.Format("Snapshots_LoadFailed", error), InfoBarSeverity.Error);
            UpdateDetailHeader();
            return;
        }

        // Keep the game card in step with what the list shows.
        game.SnapshotsKnown = true;
        game.Count = list.Count;
        game.LatestCreated = list.Count > 0 ? list.Max(s => s.Created) : 0;
        game.DiskBytes = diskBytes;
        game.Notify();

        _listedCount = list.Count;
        SnapshotList.ItemsSource = list.Select(s => new SnapshotRow(s)).ToList();
        SnapshotsEmptyText.Visibility = list.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        UpdateDetailHeader();
    }

    private void UpdateDetailHeader()
    {
        var game = _selected;
        if (game == null) return;
        DetailTitle.Text = game.DisplayName;

        var parts = new List<string> { S.Format("Snapshots_AppIdLabel", game.AppId) };
        if (game.ShowAccount) parts.Add(S.Format("Snapshots_AccountLabel", game.AccountId));
        if (_listedCount is int n) parts.Add(Plural(n, "Snapshots_CountOne", "Snapshots_CountMany"));
        if (game.DiskBytes > 0) parts.Add(S.Format("Snapshots_OnDisk", FileUtils.FormatSize(game.DiskBytes)));
        DetailSubtitle.Text = string.Join("  ·  ", parts);

        var image = new UrlToImageSourceConverter().Convert(game.HeaderUrl, typeof(ImageSource), null!,
            System.Globalization.CultureInfo.CurrentCulture) as ImageSource;
        DetailHeaderImage.Background = image != null
            ? new ImageBrush(image) { Stretch = Stretch.UniformToFill }
            : null;
        DetailHeaderImage.Visibility = image != null ? Visibility.Visible : Visibility.Collapsed;
    }

    private async void RefreshSnapshots_Click(object sender, RoutedEventArgs e)
    {
        DetailBanner.IsOpen = false;
        try { await LoadSnapshotsAsync(); }
        catch { }
    }

    private void ToggleFiles_Click(object sender, RoutedEventArgs e)
    {
        if ((sender as FrameworkElement)?.DataContext is SnapshotRow row)
            row.IsExpanded = !row.IsExpanded;
    }

    private void ShowBanner(string message, InfoBarSeverity severity)
    {
        DetailBanner.Message = message;
        DetailBanner.Severity = severity;
        DetailBanner.IsOpen = true;
    }

    private void BeginMutation(string busyText)
    {
        _mutating = true;
        BusyRing.Visibility = Visibility.Visible;
        BusyText.Text = busyText;
        SnapshotNowButton.IsEnabled = false;
        BackButton.IsEnabled = false;
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(CanAct)));
    }

    private void EndMutation()
    {
        _mutating = false;
        BusyRing.Visibility = Visibility.Collapsed;
        BusyText.Text = "";
        SnapshotNowButton.IsEnabled = true;
        BackButton.IsEnabled = true;
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(CanAct)));
    }

    // ── Snapshot now ────────────────────────────────────────────────────

    private async void SnapshotNow_Click(object sender, RoutedEventArgs e)
    {
        try { await SnapshotNowAsync(sender); }
        catch (Exception ex) { await ReportUnexpectedAsync(ex); }
    }

    private async Task SnapshotNowAsync(object sender)
    {
        var game = _selected;
        if (game == null || _cloudRoot == null || _mutating) return;

        var labelBox = new TextBox
        {
            PlaceholderText = S.Get("Snapshots_NowLabelPlaceholder"),
            MaxLength = 80,
            Margin = new Thickness(0, 12, 0, 0),
        };
        var content = new StackPanel();
        content.Children.Add(Text(S.Format("Snapshots_NowPrompt", game.DisplayName)));
        content.Children.Add(Text(S.Get("Snapshots_NowNote"), secondary: true));
        content.Children.Add(labelBox);

        var box = new MessageBox
        {
            Title = S.Get("Snapshots_NowTitle"),
            Content = content,
            PrimaryButtonText = S.Get("Snapshots_NowConfirm"),
            PrimaryButtonAppearance = ControlAppearance.Primary,
            CloseButtonText = S.Get("Snapshots_Cancel"),
        };
        box.Loaded += (_, _) => labelBox.Focus();
        if (await box.ShowDialogAsync() != MessageBoxResult.Primary) return;

        DetailBanner.IsOpen = false;
        BeginMutation(S.Get("Snapshots_Taking"));
        try
        {
            var (ok, skipped, error) = await SnapshotClient.CreateAsync(
                _provider, game.AccountId, game.AppId, _cloudRoot, labelBox.Text ?? "");
            if (!ReferenceEquals(_selected, game)) return;
            if (ok)
                ShowBanner(S.Get(skipped ? "Snapshots_Duplicate" : "Snapshots_Taken"), InfoBarSeverity.Success);
            else
                ShowBanner(error ?? "", InfoBarSeverity.Error);
        }
        finally
        {
            EndMutation();
        }
        await LoadSnapshotsAsync();
    }

    // ── Delete ──────────────────────────────────────────────────────────

    private async void Delete_Click(object sender, RoutedEventArgs e)
    {
        try { await DeleteAsync(sender); }
        catch (Exception ex) { await ReportUnexpectedAsync(ex); }
    }

    private async Task DeleteAsync(object sender)
    {
        var game = _selected;
        if (game == null || _cloudRoot == null || _mutating) return;
        if ((sender as FrameworkElement)?.DataContext is not SnapshotRow row) return;
        var snap = row.Snap;

        var content = new StackPanel();
        content.Children.Add(Text(S.Get("Snapshots_DeletePrompt")));
        content.Children.Add(Text(
            $"{game.DisplayName}  ·  {row.DateText}  ·  {row.KindLabel}", secondary: true, top: 8));
        var sizeLine = $"{Plural(snap.FileCount, "Snapshots_FilesOne", "Snapshots_FilesMany")}, {FileUtils.FormatSize(snap.TotalSize)}";
        if (row.HasLabel) sizeLine += "  ·  " + row.Label;
        content.Children.Add(Text(sizeLine, secondary: true));
        if (snap.Kind == "pre-restore")
            content.Children.Add(Text(S.Get("Snapshots_DeletePreRestoreWarning"), warning: true, top: 8));
        content.Children.Add(Text(S.Get("Snapshots_DeleteCannotUndo"), top: 8));

        // Three-second countdown before Delete is allowed.
        const int countdown = 3;
        var box = new MessageBox
        {
            Title = S.Get("Snapshots_DeleteTitle"),
            Content = content,
            PrimaryButtonText = S.Format("Snapshots_DeleteCountdown", countdown),
            PrimaryButtonAppearance = ControlAppearance.Danger,
            IsPrimaryButtonEnabled = false,
            CloseButtonText = S.Get("Snapshots_Cancel"),
        };
        int remaining = countdown;
        var timer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        timer.Tick += (_, _) =>
        {
            remaining--;
            if (remaining <= 0)
            {
                timer.Stop();
                box.IsPrimaryButtonEnabled = true;
                box.PrimaryButtonText = S.Get("Snapshots_DeleteButton");
            }
            else
            {
                box.PrimaryButtonText = S.Format("Snapshots_DeleteCountdown", remaining);
            }
        };
        timer.Start();
        var result = await box.ShowDialogAsync();
        timer.Stop();
        if (result != MessageBoxResult.Primary) return;

        DetailBanner.IsOpen = false;
        BeginMutation(S.Get("Snapshots_Deleting"));
        try
        {
            var (ok, error) = await SnapshotClient.DeleteAsync(game.AccountId, game.AppId, snap.Id, _cloudRoot);
            if (!ReferenceEquals(_selected, game)) return;
            ShowBanner(ok ? S.Get("Snapshots_Deleted") : error ?? "", ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
        }
        finally
        {
            EndMutation();
        }
        await LoadSnapshotsAsync();
    }

    // ── Restore ─────────────────────────────────────────────────────────

    private async void Restore_Click(object sender, RoutedEventArgs e)
    {
        try { await RestoreAsync(sender); }
        catch (Exception ex) { await ReportUnexpectedAsync(ex); }
    }

    private async Task RestoreAsync(object sender)
    {
        var game = _selected;
        if (game == null || _cloudRoot == null || _mutating) return;
        if ((sender as FrameworkElement)?.DataContext is not SnapshotRow row) return;
        DetailBanner.IsOpen = false;
        try
        {
            await RunRestoreAsync(game, row);
        }
        finally
        {
            if (_mutating) EndMutation();
            RestoreRunning = false;
        }
        if (ReferenceEquals(_selected, game))
            await LoadSnapshotsAsync();
    }

    private async Task RunRestoreAsync(GameEntry game, SnapshotRow row)
    {
        var snap = row.Snap;
        for (;;)
        {
            // Dry run: what would change, and whether Steam is running.
            BeginMutation(S.Get("Snapshots_Checking"));
            var preview = await SnapshotClient.RestoreAsync(
                _provider, game.AccountId, game.AppId, snap.Id, _cloudRoot!, dryRun: true);
            EndMutation();

            if (preview.SteamRunning)
            {
                if (await SteamRunningDialogAsync()) continue;
                return;
            }
            if (!preview.Ok)
            {
                await Dialog.ShowErrorAsync(S.Get("Snapshots_RestoreTitle"),
                    S.Format("Snapshots_PreviewFailed", preview.Error));
                return;
            }

            if (!await ConfirmRestoreAsync(game, row, preview)) return;

            BeginMutation(S.Get("Snapshots_Restoring"));
            RestoreRunning = true;
            SnapshotClient.RestoreResult result;
            try
            {
                result = await SnapshotClient.RestoreAsync(
                    _provider, game.AccountId, game.AppId, snap.Id, _cloudRoot!, dryRun: false);
            }
            finally
            {
                RestoreRunning = false;
                EndMutation();
            }

            if (!result.Ok && result.ErrorCode == "steam_running")
            {
                // Nothing changed; let them quit Steam and check again.
                if (await SteamRunningDialogAsync()) continue;
                return;
            }

            await ShowRestoreResultAsync(result);
            return;
        }
    }

    private static async Task<bool> SteamRunningDialogAsync()
    {
        var box = new MessageBox
        {
            Title = S.Get("Snapshots_RestoreTitle"),
            Content = Text(S.Get("Snapshots_SteamRunning")),
            PrimaryButtonText = S.Get("Snapshots_CheckAgain"),
            PrimaryButtonAppearance = ControlAppearance.Primary,
            CloseButtonText = S.Get("Snapshots_Cancel"),
        };
        return await box.ShowDialogAsync() == MessageBoxResult.Primary;
    }

    private static async Task<bool> ConfirmRestoreAsync(GameEntry game, SnapshotRow row,
                                                        SnapshotClient.RestoreResult preview)
    {
        var content = new StackPanel { MaxWidth = 460 };
        content.Children.Add(Text(S.Format("Snapshots_RestorePrompt", game.DisplayName, row.DateText)));
        content.Children.Add(Text(S.Format("Snapshots_RestoreChanges",
            Plural(preview.Files, "Snapshots_FilesOne", "Snapshots_FilesMany"),
            preview.Added, preview.Changed, preview.Removed), secondary: true, top: 8));
        content.Children.Add(Text(S.Get("Snapshots_RestoreUndoNote"), secondary: true, top: 8));
        content.Children.Add(Text(S.Get("Snapshots_RestoreSteamNote"), secondary: true, top: 8));
        content.Children.Add(Text(S.Get(preview.LocalOnly ? "Snapshots_RestoreLocalOnly" : "Snapshots_RestoreOtherDevices"),
            secondary: true, top: 8));
        if (preview.SessionActiveElsewhere)
            content.Children.Add(Text(S.Get("Snapshots_SessionElsewhere"), warning: true, top: 8));
        foreach (var w in preview.Warnings)
            content.Children.Add(Text("• " + w, warning: true, top: 4));

        var box = new MessageBox
        {
            Title = S.Get("Snapshots_RestoreTitle"),
            Content = new ScrollViewer
            {
                Content = content,
                MaxHeight = 420,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            },
            PrimaryButtonText = S.Get("Snapshots_RestoreButton"),
            PrimaryButtonAppearance = ControlAppearance.Caution,
            CloseButtonText = S.Get("Snapshots_Cancel"),
        };
        return await box.ShowDialogAsync() == MessageBoxResult.Primary;
    }

    private static async Task ShowRestoreResultAsync(SnapshotClient.RestoreResult result)
    {
        var content = new StackPanel { MaxWidth = 460 };
        if (result.Ok)
        {
            content.Children.Add(Text(S.Get("Snapshots_RestoreDone")));
            content.Children.Add(Text(S.Get("Snapshots_RestoreDoneNext"), secondary: true, top: 8));
            if (result.PreRestoreIds.Count > 0)
                content.Children.Add(Text(S.Get("Snapshots_RestoreUndoKept"), secondary: true, top: 8));
        }
        else
        {
            content.Children.Add(Text(S.Format("Snapshots_RestoreFailed", result.Error)));
            if (result.PreRestoreIds.Count > 0)
                content.Children.Add(Text(S.Get("Snapshots_RestoreFailedKept"), secondary: true, top: 8));
        }
        foreach (var w in result.Warnings)
            content.Children.Add(Text("• " + w, warning: true, top: 4));

        var box = new MessageBox
        {
            Title = S.Get("Snapshots_RestoreTitle"),
            Content = content,
            CloseButtonText = S.Get("Dialog_OK"),
            CloseButtonAppearance = result.Ok ? ControlAppearance.Primary : ControlAppearance.Danger,
        };
        // Collapse the unused primary/secondary footer buttons.
        box.Loaded += (_, _) => HideEmptyButtons(box);
        await box.ShowDialogAsync();
    }

    private static void HideEmptyButtons(DependencyObject root)
    {
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            var child = VisualTreeHelper.GetChild(root, i);
            if (child is Button btn && btn.Icon is null &&
                string.IsNullOrWhiteSpace((btn.Content as string) ?? (btn.Content as TextBlock)?.Text))
                btn.Visibility = Visibility.Collapsed;
            HideEmptyButtons(child);
        }
    }

    // ── Helpers ─────────────────────────────────────────────────────────

    private async Task ReportUnexpectedAsync(Exception ex)
    {
        if (_mutating) EndMutation();
        RestoreRunning = false;
        try { await Dialog.ShowErrorAsync(S.Get("Common_Error"), ex.Message); }
        catch { }
    }

    // The navigation view hosts the page in one scroll viewer shared by all
    // pages; switching between the list and a game starts at the top.
    private void ScrollPageToTop()
    {
        DependencyObject? node = this;
        while (node != null && node is not ScrollViewer)
            node = VisualTreeHelper.GetParent(node);
        (node as ScrollViewer)?.ScrollToTop();
    }

    internal static string Plural(long n, string oneKey, string manyKey) =>
        n == 1 ? S.Get(oneKey) : S.Format(manyKey, n);

    private static TextBlock Text(string text, bool secondary = false, bool warning = false, double top = 0)
    {
        var tb = new TextBlock
        {
            Text = text,
            TextWrapping = TextWrapping.Wrap,
            Margin = new Thickness(0, top, 0, 0),
        };
        if (warning)
            tb.Foreground = new SolidColorBrush(Color.FromRgb(0xE6, 0x9B, 0x2E));
        else
            tb.SetResourceReference(TextBlock.ForegroundProperty,
                secondary ? "TextFillColorSecondaryBrush" : "TextFillColorPrimaryBrush");
        return tb;
    }

    // ── View models ─────────────────────────────────────────────────────

    public sealed class GameEntry : INotifyPropertyChanged
    {
        public event PropertyChangedEventHandler? PropertyChanged;

        public GameEntry(string accountId, uint appId)
        {
            AccountId = accountId;
            AppId = appId;
        }

        public static string MakeKey(string accountId, uint appId) => accountId + "/" + appId;
        public string Key => MakeKey(AccountId, AppId);

        public string AccountId { get; }
        public uint AppId { get; }
        public string? Name { get; set; }
        public string? HeaderUrl { get; set; }
        public int Count { get; set; }
        public long LatestCreated { get; set; }
        public long DiskBytes { get; set; }
        public bool SnapshotsKnown { get; set; }
        public bool ShowAccount { get; set; }
        public bool AppsLoading { get; set; }

        public string DisplayName => string.IsNullOrEmpty(Name) ? S.Format("Snapshots_AppName", AppId) : Name!;

        public string Subtitle
        {
            get
            {
                var parts = new List<string>();
                if (!SnapshotsKnown)
                    parts.Add(AppsLoading ? S.Get("Snapshots_Loading") : S.Format("Snapshots_AppIdLabel", AppId));
                else if (Count <= 0)
                    parts.Add(S.Get("Snapshots_NoneYet"));
                else
                {
                    parts.Add(Plural(Count, "Snapshots_CountOne", "Snapshots_CountMany"));
                    parts.Add(S.Format("Snapshots_Latest", SnapshotClient.FormatDate(LatestCreated)));
                    parts.Add(FileUtils.FormatSize(DiskBytes));
                }
                if (ShowAccount) parts.Add(S.Format("Snapshots_AccountLabel", AccountId));
                return string.Join("  ·  ", parts);
            }
        }

        public void ResetCounts()
        {
            Count = 0;
            LatestCreated = 0;
            DiskBytes = 0;
            SnapshotsKnown = false;
        }

        /// <summary>Refresh every binding on this card.</summary>
        public void Notify() => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(string.Empty));
    }

    public sealed class SnapshotRow : INotifyPropertyChanged
    {
        public event PropertyChangedEventHandler? PropertyChanged;

        public SnapshotRow(SnapshotClient.Snapshot snap)
        {
            Snap = snap;
            KindLabel = SnapshotClient.KindLabel(snap.Kind);
            Files = snap.Files.Select(f => new FileRow(f)).ToList();
        }

        public SnapshotClient.Snapshot Snap { get; }
        public string DateText => SnapshotClient.FormatDate(Snap.Created);
        public string KindLabel { get; }

        public Brush KindBrush => Snap.Kind switch
        {
            "manual" => Badge(0x2E, 0xA0, 0x43),
            "cloud" => Badge(0x2F, 0x81, 0xF7),
            "pre-restore" => Badge(0xE6, 0x9B, 0x2E),
            _ => Badge(0x8A, 0x8A, 0x8A),
        };

        public string DetailText
        {
            get
            {
                var parts = new List<string>
                {
                    S.Format("Snapshots_ChangeNumber", Snap.ChangeNumber),
                    Plural(Snap.FileCount, "Snapshots_FilesOne", "Snapshots_FilesMany"),
                    FileUtils.FormatSize(Snap.TotalSize),
                };
                if (Snap.Kind == "cloud" && !string.IsNullOrEmpty(Snap.Machine))
                    parts.Add(S.Format("Snapshots_FromMachine", Snap.Machine));
                return string.Join("  ·  ", parts);
            }
        }

        // The CLI labels unlabelled manual snapshots "Manual"; don't repeat the badge.
        public string Label => Snap.Label;
        public bool HasLabel => !string.IsNullOrEmpty(Snap.Label) &&
                                !string.Equals(Snap.Label, KindLabel, StringComparison.CurrentCultureIgnoreCase) &&
                                !string.Equals(Snap.Label, "Manual", StringComparison.Ordinal);

        public IReadOnlyList<FileRow> Files { get; }
        public bool HasFiles => Files.Count > 0;

        private bool _isExpanded;
        public bool IsExpanded
        {
            get => _isExpanded;
            set
            {
                if (_isExpanded == value) return;
                _isExpanded = value;
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(IsExpanded)));
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(FilesToggleText)));
            }
        }

        public string FilesToggleText =>
            S.Format(IsExpanded ? "Snapshots_HideFiles" : "Snapshots_ShowFiles", Files.Count);

        private static Brush Badge(byte r, byte g, byte b)
        {
            var brush = new SolidColorBrush(Color.FromArgb(0x55, r, g, b));
            brush.Freeze();
            return brush;
        }
    }

    public sealed class FileRow
    {
        public FileRow(SnapshotClient.SnapshotFile f)
        {
            Name = f.Name;
            SizeText = FileUtils.FormatSize(f.Size);
            DateText = f.Timestamp > 0 ? SnapshotClient.FormatDate(f.Timestamp) : "";
        }

        public string Name { get; }
        public string SizeText { get; }
        public string DateText { get; }
    }
}
