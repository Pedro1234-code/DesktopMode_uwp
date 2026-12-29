using System;
using System.Numerics;
using Windows.UI.Composition;
using Windows.UI.Xaml.Hosting;
using Microsoft.Extensions.DependencyInjection;
using Windows.UI;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Controls.Primitives;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Animation;
using factoryos_10x_shell.Library.Services.Managers;

namespace factoryos_10x_shell.Views
{
    public sealed partial class Default10xBar
    {
        private readonly IStartManagerService startState = App.ServiceProvider.GetRequiredService<IStartManagerService>();
        private readonly Windows.UI.ViewManagement.UISettings motionSettings = new Windows.UI.ViewManagement.UISettings();
        private Storyboard startMotion;
        private string startPose;
        private bool startOpen;

        private void InitializeStartVisual()
        {
            foreach (var child in Windows11Tray.Children)
            {
                if (child is Button button)
                    button.RegisterPropertyChangedCallback(ButtonBase.IsPressedProperty, (sender, property) =>
                        AnimateIconPress(button.Content as FrameworkElement, button.IsPressed, motionSettings));
            }
            OverviewHost.Loaded += (sender, args) => RefreshOverview();
            OverviewHost.SizeChanged += (sender, args) => RefreshOverview();
            OverviewHost.ActualThemeChanged += (sender, args) => RefreshOverview();
            Windows11TaskViewButton.RegisterPropertyChangedCallback(UIElement.VisibilityProperty,
                (sender, property) => RefreshOverview());
            Windows11TaskViewButton.RegisterPropertyChangedCallback(ButtonBase.IsPressedProperty, TaskViewInteractionChanged);
            Windows11StartButton.RegisterPropertyChangedCallback(ButtonBase.IsPressedProperty, StartInteractionChanged);
            Windows11StartButton.RegisterPropertyChangedCallback(ButtonBase.IsPointerOverProperty, StartInteractionChanged);
            Loaded += (sender, args) =>
            {
                startState.StartVisibilityChanged += StartVisibilityChanged;
                _windowManager.TaskViewChanged += TaskViewStateChanged;
                UpdateTaskViewPose(false);
                ResetStartVisual();
            };
            Unloaded += (sender, args) =>
            {
                startState.StartVisibilityChanged -= StartVisibilityChanged;
                startMotion?.Stop();
                ResetIconPress(StartArtwork, false);
                ResetIconPress(OverviewArtwork, false);
                _windowManager.TaskViewChanged -= TaskViewStateChanged;
                ReleaseOverview();
            };
        }

        private void RefreshOverview()
        {
            ReleaseOverview();
            if (!OverviewHost.IsLoaded) return;
            try { CreateOverview(); }
            catch (Exception error)
            {
                System.Diagnostics.Debug.WriteLine("Task View composition unavailable: " + error);
                ReleaseOverview();
            }
        }

        // TaskView-resolved.csv: both panes use the 24-unit coordinate system.
        // The large scale track belongs to the intersection inside the upper pane.
        private enum OverviewPose { Closed, Pressed, Open, PressedOn }
        private OverviewPose overviewPose;
        private ContainerVisual overviewLower, overviewUpper, overviewIntersection;
        private SpriteVisual overviewEdge, overviewShadow;
        private CompositionMaskBrush overviewOverlapBrush;
        private CompositionBrush overviewClosedMask, overviewOpenMask;
        private CompositionEasingFunction[] overviewCurves;

        private void TaskViewStateChanged(object sender, EventArgs args)
            => UpdateTaskViewPose(motionSettings.AnimationsEnabled);

        private void TaskViewInteractionChanged(DependencyObject sender, DependencyProperty property)
        {
            AnimateIconPress(OverviewArtwork, Windows11TaskViewButton.IsPressed, motionSettings);
            if (Windows11TaskViewButton.IsPressed)
                UpdateTaskViewPose(motionSettings.AnimationsEnabled);
            else
                // Let Click publish the new window-manager state first.
                _ = Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal,
                    () => UpdateTaskViewPose(motionSettings.AnimationsEnabled));
        }

        private void ReleaseOverview()
        {
            ElementCompositionPreview.SetElementChildVisual(OverviewHost, null);
            overviewLower = overviewUpper = overviewIntersection = null;
            overviewEdge = overviewShadow = null;
            overviewCurves = null;
            overviewOverlapBrush = null;
            overviewClosedMask = overviewOpenMask = null;
            OverviewFallback.Visibility = Visibility.Visible;
        }

        private void CreateOverview()
        {
            if (OverviewHost.ActualWidth <= 0 || Windows11TaskViewButton.Visibility != Visibility.Visible ||
                new Windows.UI.ViewManagement.AccessibilitySettings().HighContrast) return;
            var c = ElementCompositionPreview.GetElementVisual(OverviewHost).Compositor;
            var root = c.CreateContainerVisual();
            root.Size = new Vector2(24);
            var size = new Vector2(32);
            var origin = new Vector3(16, 16, 0);
            bool dark = ActualTheme == ElementTheme.Dark;

            CompositionLinearGradientBrush Gradient(Vector2 start, Vector2 end, uint a, uint b)
            {
                var brush = c.CreateLinearGradientBrush();
                brush.StartPoint = (start + new Vector2(16)) / 32;
                brush.EndPoint = (end + new Vector2(16)) / 32;
                Color Rgb(uint rgb) => Color.FromArgb(255, (byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb);
                brush.ColorStops.Add(c.CreateColorGradientStop(0, Rgb(a)));
                brush.ColorStops.Add(c.CreateColorGradientStop(1, Rgb(b)));
                return brush;
            }

            SpriteVisual Tile(ContainerVisual parent, CompositionBrush paint, CompositionBrush mask)
            {
                var clipped = c.CreateMaskBrush();
                clipped.Source = paint;
                clipped.Mask = mask;
                var tile = c.CreateSpriteVisual();
                tile.Size = size;
                tile.Offset = -origin;
                tile.Brush = clipped;
                parent.Children.InsertAtTop(tile);
                return tile;
            }

            var lowerGradient = Gradient(new Vector2(5.373f, 8.344f), new Vector2(-6.202f, -7.603f),
                dark ? 0x565656u : 0x1f1f1fu, dark ? 0x717171u : 0x474644u);
            if (dark) lowerGradient.ColorStops.Add(c.CreateColorGradientStop(.5f, Color.FromArgb(255, 100, 100, 100)));
            overviewLower = c.CreateContainerVisual();
            root.Children.InsertAtTop(overviewLower);
            Tile(overviewLower, lowerGradient, OverviewPath1.GetAlphaMask());
            Tile(overviewLower, c.CreateColorBrush(Color.FromArgb(63, 0, 0, 0)), OverviewPath2.GetAlphaMask());

            overviewUpper = c.CreateContainerVisual();
            root.Children.InsertAtTop(overviewUpper);
            var pane = OverviewPath4.GetAlphaMask();
            Tile(overviewUpper, Gradient(new Vector2(-5.875f, -8.125f), new Vector2(3.25f, 7.875f),
                0xffffff, 0xe6e6e6), pane);

            // DestinationIn: render the edge and moving overlap off-tree, then
            // multiply their combined alpha by path 4. Keep the pane itself opaque.
            var details = c.CreateContainerVisual();
            details.Size = size;
            var black = c.CreateColorBrush(Colors.Black);
            overviewEdge = Tile(details, black, OverviewPath5.GetAlphaMask());
            overviewEdge.Offset = Vector3.Zero;
            overviewIntersection = c.CreateContainerVisual();
            overviewIntersection.Offset = origin + new Vector3(-6.058f, 5.125f, 0);
            overviewIntersection.CenterPoint = new Vector3(-2.842f, 2.443f, 0);
            details.Children.InsertAtTop(overviewIntersection);
            var overlap = Gradient(new Vector2(5.373f, 8.344f), new Vector2(-6.202f, -7.603f), 0x1f1f1f, 0x474644);
            overviewClosedMask = OverviewPath6.GetAlphaMask();
            overviewOpenMask = OverviewPath7.GetAlphaMask();
            var overlapTile = Tile(overviewIntersection, overlap, overviewClosedMask);
            overlapTile.Opacity = .25f;
            overviewOverlapBrush = (CompositionMaskBrush)overlapTile.Brush;
            var surface = c.CreateVisualSurface();
            surface.SourceVisual = details;
            surface.SourceSize = size;
            Tile(overviewUpper, c.CreateSurfaceBrush(surface), pane);

            // Shadow shares the overlap pivot but sits behind the upper pane.
            var shadowHost = c.CreateContainerVisual();
            root.Children.InsertBelow(shadowHost, overviewUpper);
            void Follow(ContainerVisual destination, ContainerVisual source, string property)
            {
                var binding = c.CreateExpressionAnimation("layer." + property);
                binding.SetReferenceParameter("layer", source);
                destination.StartAnimation(property, binding);
            }
            Follow(shadowHost, overviewUpper, "Offset");
            Follow(shadowHost, overviewUpper, "Scale");
            var shadowPivot = c.CreateContainerVisual();
            shadowHost.Children.InsertAtTop(shadowPivot);
            shadowPivot.Offset = overviewIntersection.Offset - origin;
            shadowPivot.CenterPoint = overviewIntersection.CenterPoint;
            Follow(shadowPivot, overviewIntersection, "Scale");
            overviewShadow = Tile(shadowPivot, black, OverviewPath3.GetAlphaMask());
            overviewShadow.Scale = new Vector3(.69928f, .69121f, 1);
            overviewShadow.Offset = new Vector3(2.84f, -2.535f, 0) - origin * overviewShadow.Scale;

            overviewCurves = new CompositionEasingFunction[]
            {
                c.CreateCubicBezierEasingFunction(new Vector2(.167f), new Vector2(0, 1)),
                c.CreateCubicBezierEasingFunction(new Vector2(.85f, 0), new Vector2(.75f, 1)),
                c.CreateCubicBezierEasingFunction(new Vector2(.35f, 0), new Vector2(0, 1)),
                c.CreateCubicBezierEasingFunction(new Vector2(.167f), new Vector2(.833f)),
                c.CreateCubicBezierEasingFunction(new Vector2(.167f), new Vector2(.45f, 1))
            };
            UpdateTaskViewPose(false);
            ElementCompositionPreview.SetElementChildVisual(OverviewHost, root);
            OverviewFallback.Visibility = Visibility.Collapsed;
        }

        // Columns: lower offset, upper offset, lower scale, upper scale, mask scale.
        private static readonly Vector3[,] OverviewTracks =
        {
            { new Vector3(8.877f,14.531f,0), new Vector3(14.936f,9.406f,0), Vector3.One, Vector3.One, Vector3.One },
            { new Vector3(10.830f,12.484f,0), new Vector3(12.998f,11.438f,0), new Vector3(1.1f,1.12f,1), new Vector3(1.1f,1.12f,1), new Vector3(1.34973f,1.42f,1) },
            { new Vector3(8.877f,15.594f,0), new Vector3(14.998f,8.344f,0), new Vector3(.88f,.87f,1), new Vector3(.88f,.87f,1), new Vector3(.94068f,.67268f,1) },
            { new Vector3(7.158f,17.375f,0), new Vector3(16.717f,7.219f,0), new Vector3(.8f,.78488f,1), new Vector3(.8f,.76f,1), new Vector3(.6714f,.39141f,1) }
        };

        private void UpdateTaskViewPose(bool animate)
        {
            if (overviewCurves == null) return;
            bool open = _windowManager.IsTaskViewOpen;
            bool pressed = Windows11TaskViewButton.IsPressed;
            var next = pressed ? (open ? OverviewPose.PressedOn : OverviewPose.Pressed)
                               : (open ? OverviewPose.Open : OverviewPose.Closed);
            var previous = overviewPose;
            if (animate && previous == next) return;
            overviewPose = next;
            if (animate && ((previous == OverviewPose.Open && next == OverviewPose.PressedOn) ||
                            (previous == OverviewPose.PressedOn && next == OverviewPose.Open))) return;

            overviewOverlapBrush.Mask = open ? overviewOpenMask : overviewClosedMask;
            int target = open ? 2 : pressed ? 1 : 0;
            bool bounce = open && !pressed && (previous == OverviewPose.Pressed ||
                (previous == OverviewPose.Closed && !Windows11TaskViewButton.IsPointerOver));
            int lead = bounce && previous == OverviewPose.Closed ? 10 : 0;
            double frames = bounce ? lead + 19 :
                previous == OverviewPose.Open && !Windows11TaskViewButton.IsPointerOver ? 9.05 : 9;
            var c = overviewLower.Compositor;
            TimeSpan Duration(double count) => TimeSpan.FromTicks((long)Math.Round(count * TimeSpan.TicksPerSecond / 60));
            void Track(ContainerVisual layer, string property, int channel)
            {
                var end = OverviewTracks[target, channel];
                if (!animate)
                {
                    layer.StopAnimation(property);
                    if (property == "Scale") layer.Scale = end;
                    else layer.Offset = end;
                    return;
                }
                var motion = c.CreateVector3KeyFrameAnimation();
                motion.Duration = Duration(frames);
                motion.InsertExpressionKeyFrame(0, "this.StartingValue");
                if (lead > 0) motion.InsertKeyFrame((float)(lead / frames), OverviewTracks[1, channel], overviewCurves[0]);
                if (bounce) motion.InsertKeyFrame((float)((lead + 7) / frames), OverviewTracks[3, channel], overviewCurves[1]);
                motion.InsertKeyFrame(1, end, overviewCurves[bounce ? 2 : pressed ? 0 : 4]);
                layer.StartAnimation(property, motion);
            }
            Track(overviewLower, "Offset", 0);
            Track(overviewUpper, "Offset", 1);
            Track(overviewLower, "Scale", 2);
            Track(overviewUpper, "Scale", 3);
            Track(overviewIntersection, "Scale", 4);

            void Fade(SpriteVisual layer, float end, int hold, int length)
            {
                if (!animate)
                {
                    layer.StopAnimation("Opacity");
                    layer.Opacity = end;
                    return;
                }
                var fade = c.CreateScalarKeyFrameAnimation();
                fade.Duration = Duration(length);
                fade.InsertExpressionKeyFrame(0, "this.StartingValue");
                if (hold > 0) fade.InsertExpressionKeyFrame((float)hold / length, "this.StartingValue");
                fade.InsertKeyFrame(1, end, overviewCurves[3]);
                layer.StartAnimation("Opacity", fade);
            }
            Fade(overviewEdge, target == 0 ? .08f : .07f, pressed || lead > 0 ? 2 : 0,
                lead > 0 ? 10 : pressed ? 9 : 5);
            Fade(overviewShadow, open ? .10f : .05f, bounce ? lead + 7 : 0, bounce ? lead + 17 : 5);
        }

        private void ResetStartVisual()
        {
            startMotion?.Stop();
            ResetIconPress(StartArtwork, Windows11StartButton.IsPressed);
            startOpen = startState.IsStartOpen;
            startPose = null;
            RefreshStartVisual();
        }

        private void StartVisibilityChanged(object sender, Library.Events.StartVisibilityChangedEventArgs e)
        {
            startOpen = e.CurrentVisibility;
            RefreshStartVisual();
        }

        private void StartInteractionChanged(DependencyObject sender, DependencyProperty property)
        {
            if (property == ButtonBase.IsPressedProperty)
                AnimateIconPress(StartArtwork, Windows11StartButton.IsPressed, motionSettings);

            // Button releases before invoking its command. Let the menu visibility
            // event select the pressed-to-open segment during this input turn.
            if (property == ButtonBase.IsPressedProperty && !Windows11StartButton.IsPressed)
            {
                _ = Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal, RefreshStartVisual);
                return;
            }
            RefreshStartVisual();
        }

        private static readonly Vector3 PressedIconScale = new Vector3(.8f, .8f, 1);

        internal static void ResetIconPress(FrameworkElement artwork, bool pressed)
        {
            if (artwork == null) return;
            var visual = ElementCompositionPreview.GetElementVisual(artwork);
            visual.StopAnimation("Scale");
            visual.CenterPoint = new Vector3((float)artwork.ActualWidth / 2, (float)artwork.ActualHeight / 2, 0);
            visual.Scale = pressed ? PressedIconScale : Vector3.One;
        }

        // Taskbar.View.dll SharedAnimations::Initialize, RVA 0x2CE3C7..0x2CE530.
        // Animate the artwork alone. Omitting frame zero lets Composition pick
        // up the currently displayed scale when the user reverses mid-press.
        internal static void AnimateIconPress(FrameworkElement artwork, bool pressed,
            Windows.UI.ViewManagement.UISettings settings)
        {
            if (artwork == null) return;
            if (!settings.AnimationsEnabled || !artwork.IsLoaded)
            {
                ResetIconPress(artwork, pressed);
                return;
            }

            var visual = ElementCompositionPreview.GetElementVisual(artwork);
            visual.CenterPoint = new Vector3((float)artwork.ActualWidth / 2, (float)artwork.ActualHeight / 2, 0);
            var compositor = visual.Compositor;
            var motion = compositor.CreateVector3KeyFrameAnimation();
            if (pressed)
            {
                motion.Duration = TimeSpan.FromMilliseconds(167);
                motion.InsertKeyFrame(1, PressedIconScale,
                    compositor.CreateCubicBezierEasingFunction(Vector2.Zero, Vector2.UnitY));
            }
            else
            {
                motion.Duration = TimeSpan.FromMilliseconds(500);
                motion.InsertKeyFrame(.33f, new Vector3(1.02f, 1.02f, 1),
                    compositor.CreateCubicBezierEasingFunction(new Vector2(.85f, 0), new Vector2(.75f, 1)));
                motion.InsertKeyFrame(1, Vector3.One,
                    compositor.CreateCubicBezierEasingFunction(new Vector2(.35f, 0), Vector2.UnitY));
            }
            visual.StartAnimation("Scale", motion);
        }

        private void RefreshStartVisual()
        {
            if (Windows11StartButton.Visibility != Visibility.Visible) return;
            bool dark = ActualTheme == ElementTheme.Dark;
            bool pressed = Windows11StartButton.IsPressed;
            bool hover = Windows11StartButton.IsPointerOver;
            string next = (pressed ? "Pressed" : hover ? "PointerOver" : "Normal") + (startOpen ? "On" : "Off");
            if (next == startPose) return;

            int alpha = pressed ? (dark ? 10 : 76) : hover && startOpen ? (dark ? 21 : 179)
                : hover || startOpen ? (dark ? 15 : 128) : 0;
            StartPlate.Background = new SolidColorBrush(Color.FromArgb((byte)alpha, 255, 255, 255));
            StartPlate.BorderBrush = pressed
                ? new SolidColorBrush(dark ? Color.FromArgb(10, 255, 255, 255) : Color.FromArgb(5, 0, 0, 0))
                : alpha == 0 ? null : (Brush)Application.Current.Resources["Windows11TaskbarHoverStroke"];

            string previous = startPose;
            startPose = next;
            if (pressed && previous?.StartsWith("Pressed", StringComparison.Ordinal) == true) return;
            bool play = previous != null && motionSettings.AnimationsEnabled;
            string transition = previous + "To" + next;
            startMotion?.Stop();
            startMotion = new Storyboard();
            foreach (UIElement layer in StartArtwork.Children) layer.Opacity = 0;
            int z = 0;
            UIElement Show(int index)
            {
                var layer = StartArtwork.Children[(dark ? 0 : 17) + index];
                Canvas.SetZIndex(layer, z++);
                layer.Opacity = 1;
                return layer;
            }

            void Animate(int index, params double[] keys)
            {
                var layer = Show(index);
                layer.Opacity = keys[keys.Length - 1];
                if (!play) return;
                var animation = new DoubleAnimationUsingKeyFrames();
                for (int i = 0; i < keys.Length; i += 2)
                {
                    animation.KeyFrames.Add(new LinearDoubleKeyFrame
                    {
                        KeyTime = KeyTime.FromTimeSpan(TimeSpan.FromTicks((long)(keys[i] * 10000))),
                        Value = keys[i + 1]
                    });
                }
                Storyboard.SetTarget(animation, layer);
                Storyboard.SetTargetProperty(animation, "Opacity");
                startMotion.Children.Add(animation);
            }

            // A release can precede the command or follow it. Use the destination
            // pose when the native marker table has no direct transition.
            if (!DrawStartSegment(dark, transition, Show, Animate))
            {
                play = false;
                bool fromOn = next == "NormalOff" || (startOpen && next != "NormalOn");
                DrawStartSegment(dark, (fromOn ? "NormalOnTo" : "NormalOffTo") + next, Show, Animate);
            }
            if (startMotion.Children.Count > 0) startMotion.Begin();
        }

        private delegate void LayerAnimation(int layer, params double[] keys);

        // Start-segments.csv in back-to-front order. Key pairs are milliseconds
        // relative to the segment start and opacity, clipped to local visibility.
        private static bool DrawStartSegment(bool dark, string transition, Func<int, UIElement> Show, LayerAnimation Animate)
        {
            switch ((dark ? "StartDark" : "StartLight") + transition)
            {
                case "StartDarkNormalOnToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Show(4);
                    break;
                case "StartDarkNormalOnToPointerOverOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Show(4);
                    break;
                case "StartDarkNormalOnToPressedOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Show(4);
                    break;
                case "StartDarkNormalOffToNormalOn":
                    Show(0);
                    Show(5);
                    Show(6);
                    Show(3);
                    Show(4);
                    Animate(7, 0, 0, 132.5, 0, 182.5, 1, 265.8334, 0, 265.8334, 0);
                    Animate(8, 0, 0, 149.1667, 0, 199.1667, 1, 282.5, 0, 282.5, 0);
                    Animate(9, 0, 0, 165.8334, 0, 215.8334, 1, 299.1667, 0, 299.1667, 0);
                    Animate(10, 0, 0, 182.5, 0, 232.5, 1, 315.8334, 0, 315.8334, 0);
                    Animate(11, 0, 0.01, 82.5001, 1, 132.5, 0, 132.5, 0);
                    Animate(12, 0, 0, 15.8334, 0, 99.1667, 1, 149.1667, 0, 149.1667, 0);
                    Animate(13, 0, 0, 32.5001, 0, 115.8334, 1, 165.8334, 0, 165.8334, 0);
                    Animate(14, 0, 0, 49.1667, 0, 132.5, 1, 182.5, 0, 182.5, 0);
                    break;
                case "StartDarkNormalOffToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Show(4);
                    break;
                case "StartDarkNormalOffToPressedOff":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(11, 0, 0.0056, 149.1667, 1, 150, 1);
                    Animate(12, 0, 0, 15.8334, 0, 149.1667, 1, 150, 1);
                    Animate(13, 0, 0, 32.5001, 0, 149.1667, 1, 150, 1);
                    Animate(14, 0, 0, 49.1667, 0, 149.1667, 1, 150, 1);
                    break;
                case "StartDarkPointerOverOnToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPointerOverOnToNormalOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPointerOverOnToPressedOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPointerOverOffToPointerOverOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPointerOverOffToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPointerOverOffToPressedOff":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(11, 0, 0.0056, 149.1667, 1, 150, 1);
                    Animate(12, 0, 0, 15.8334, 0, 149.1667, 1, 150, 1);
                    Animate(13, 0, 0, 32.5001, 0, 149.1667, 1, 150, 1);
                    Animate(14, 0, 0, 49.1667, 0, 149.1667, 1, 150, 1);
                    break;
                case "StartDarkPressedOnToPressedOff":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(11, 0, 0.0056, 149.1666, 1, 150, 1);
                    Animate(12, 0, 0, 15.8333, 0, 149.1666, 1, 150, 1);
                    Animate(13, 0, 0, 32.5001, 0, 149.1666, 1, 150, 1);
                    Animate(14, 0, 0, 49.1666, 0, 149.1666, 1, 150, 1);
                    break;
                case "StartDarkPressedOnToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPressedOnToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartDarkPressedOffToPressedOn":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(11, 0, 0.9944, 149.1666, 0, 150, 0);
                    Animate(12, 0, 0.9938, 132.5, 0, 149.1666, 0, 149.1666, 0);
                    Animate(13, 0, 0.9929, 115.8333, 0, 132.5, 0, 132.5, 0);
                    Animate(14, 0, 0.9917, 99.1667, 0, 115.8333, 0, 115.8333, 0);
                    break;
                case "StartDarkPressedOffToPointerOverOn":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(7, 0, 0, 49.1666, 0, 99.1667, 1, 265.8333, 0, 265.8333, 0);
                    Animate(8, 0, 0, 65.8333, 0, 115.8332, 1, 282.4999, 0, 282.4999, 0);
                    Animate(9, 0, 0, 82.4999, 0, 132.5, 1, 299.1667, 0, 299.1667, 0);
                    Animate(10, 0, 0, 99.1667, 0, 149.1666, 1, 315.8332, 0, 315.8332, 0);
                    Animate(11, 0, 0.9833, 49.1666, 0, 49.1666, 0);
                    Animate(12, 0, 1, 15.8332, 1, 65.8333, 0, 82.4999, 0, 82.4999, 0);
                    Animate(13, 0, 1, 32.5, 1, 82.4999, 0, 99.1667, 0, 99.1667, 0);
                    Animate(14, 0, 1, 49.1666, 1, 99.1667, 0, 115.8332, 0, 115.8332, 0);
                    break;
                case "StartDarkPressedOffToNormalOn":
                    Show(0);
                    Show(15);
                    Show(16);
                    Show(3);
                    Animate(7, 0, 0, 49.1666, 0, 99.1667, 1, 265.8333, 0, 265.8333, 0);
                    Animate(8, 0, 0, 65.8333, 0, 115.8332, 1, 282.4999, 0, 282.4999, 0);
                    Animate(9, 0, 0, 82.4999, 0, 132.5, 1, 299.1667, 0, 299.1667, 0);
                    Animate(10, 0, 0, 99.1667, 0, 149.1666, 1, 315.8332, 0, 315.8332, 0);
                    Animate(11, 0, 0.9833, 49.1666, 0, 49.1666, 0);
                    Animate(12, 0, 1, 15.8332, 1, 65.8333, 0, 82.4999, 0, 82.4999, 0);
                    Animate(13, 0, 1, 32.5, 1, 82.4999, 0, 99.1667, 0, 99.1667, 0);
                    Animate(14, 0, 1, 49.1666, 1, 99.1667, 0, 115.8332, 0, 115.8332, 0);
                    break;
                case "StartLightNormalOnToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightNormalOnToPointerOverOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightNormalOnToPressedOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightNormalOffToNormalOn":
                    Show(0);
                    Show(4);
                    Show(5);
                    Show(3);
                    Animate(6, 0, 0, 132.5, 0, 182.5, 1, 265.8334, 0, 265.8334, 0);
                    Animate(7, 0, 0, 149.1667, 0, 199.1667, 1, 282.5, 0, 282.5, 0);
                    Animate(8, 0, 0, 165.8334, 0, 215.8334, 1, 299.1667, 0, 299.1667, 0);
                    Animate(9, 0, 0, 182.5, 0, 232.5, 1, 315.8334, 0, 315.8334, 0);
                    Animate(10, 0, 0.01, 82.5001, 1, 132.5, 0, 132.5, 0);
                    Animate(11, 0, 0, 15.8334, 0, 99.1667, 1, 149.1667, 0, 149.1667, 0);
                    Animate(12, 0, 0, 32.5001, 0, 115.8334, 1, 165.8334, 0, 165.8334, 0);
                    Animate(13, 0, 0, 49.1667, 0, 132.5, 1, 182.5, 0, 182.5, 0);
                    break;
                case "StartLightNormalOffToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightNormalOffToPressedOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Animate(10, 0, 0.0056, 149.1667, 1, 150, 1);
                    Animate(14, 0, 0, 15.8334, 0, 149.1667, 1, 150, 1);
                    Animate(15, 0, 0, 32.5001, 0, 149.1667, 1, 150, 1);
                    Animate(13, 0, 0, 49.1667, 0, 149.1667, 1, 150, 1);
                    break;
                case "StartLightPointerOverOnToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPointerOverOnToNormalOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPointerOverOnToPressedOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPointerOverOffToPointerOverOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPointerOverOffToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPointerOverOffToPressedOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Animate(10, 0, 0.0056, 149.1667, 1, 150, 1);
                    Animate(14, 0, 0, 15.8334, 0, 149.1667, 1, 150, 1);
                    Animate(15, 0, 0, 32.5001, 0, 149.1667, 1, 150, 1);
                    Animate(13, 0, 0, 49.1667, 0, 149.1667, 1, 150, 1);
                    break;
                case "StartLightPressedOnToPressedOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Animate(10, 0, 0.0056, 149.1666, 1, 150, 1);
                    Animate(14, 0, 0, 15.8333, 0, 149.1666, 1, 150, 1);
                    Animate(15, 0, 0, 32.5001, 0, 149.1666, 1, 150, 1);
                    Animate(13, 0, 0, 49.1666, 0, 149.1666, 1, 150, 1);
                    break;
                case "StartLightPressedOnToPointerOverOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPressedOnToNormalOff":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    break;
                case "StartLightPressedOffToPressedOn":
                    Show(0);
                    Show(1);
                    Show(2);
                    Show(3);
                    Animate(10, 0, 0.9944, 149.1666, 0, 150, 0);
                    Animate(14, 0, 0.9938, 132.5, 0, 149.1666, 0, 149.1666, 0);
                    Animate(15, 0, 0.9929, 115.8333, 0, 132.5, 0, 132.5, 0);
                    Animate(13, 0, 0.9917, 99.1667, 0, 115.8333, 0, 115.8333, 0);
                    break;
                case "StartLightPressedOffToPointerOverOn":
                    Show(0);
                    Show(4);
                    Show(5);
                    Show(3);
                    Animate(10, 0, 0.9833, 49.1666, 0, 49.1666, 0);
                    Animate(6, 0, 0, 49.1666, 0, 99.1667, 1, 265.8333, 0, 265.8333, 0);
                    Animate(7, 0, 0, 65.8333, 0, 115.8332, 1, 282.4999, 0, 282.4999, 0);
                    Animate(11, 0, 1, 15.8332, 1, 65.8333, 0, 82.4999, 0, 82.4999, 0);
                    Animate(8, 0, 0, 82.4999, 0, 132.5, 1, 299.1667, 0, 299.1667, 0);
                    Animate(12, 0, 1, 32.5, 1, 82.4999, 0, 99.1667, 0, 99.1667, 0);
                    Animate(9, 0, 0, 99.1667, 0, 149.1666, 1, 315.8332, 0, 315.8332, 0);
                    Animate(13, 0, 1, 49.1666, 1, 99.1667, 0, 115.8332, 0, 115.8332, 0);
                    break;
                case "StartLightPressedOffToNormalOn":
                    Show(0);
                    Show(4);
                    Show(5);
                    Show(3);
                    Animate(6, 0, 0, 49.1666, 0, 99.1667, 1, 265.8333, 0, 265.8333, 0);
                    Animate(7, 0, 0, 65.8333, 0, 115.8332, 1, 282.4999, 0, 282.4999, 0);
                    Animate(8, 0, 0, 82.4999, 0, 132.5, 1, 299.1667, 0, 299.1667, 0);
                    Animate(9, 0, 0, 99.1667, 0, 149.1666, 1, 315.8332, 0, 315.8332, 0);
                    Animate(10, 0, 0.9833, 49.1666, 0, 49.1666, 0);
                    Animate(11, 0, 1, 15.8332, 1, 65.8333, 0, 82.4999, 0, 82.4999, 0);
                    Animate(12, 0, 1, 32.5, 1, 82.4999, 0, 99.1667, 0, 99.1667, 0);
                    Animate(13, 0, 1, 49.1666, 1, 99.1667, 0, 115.8332, 0, 115.8332, 0);
                    break;
                default: return false;
            }
            return true;
        }
    }
}
