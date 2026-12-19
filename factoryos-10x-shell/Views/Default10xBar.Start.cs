using System;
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
        private Storyboard startPressMotion;
        private string startPose;
        private bool startOpen;

        private void InitializeStartVisual()
        {
            Windows11StartButton.RegisterPropertyChangedCallback(ButtonBase.IsPressedProperty, StartInteractionChanged);
            Windows11StartButton.RegisterPropertyChangedCallback(ButtonBase.IsPointerOverProperty, StartInteractionChanged);
            Loaded += (sender, args) =>
            {
                startState.StartVisibilityChanged += StartVisibilityChanged;
                ResetStartVisual();
            };
            Unloaded += (sender, args) =>
            {
                startState.StartVisibilityChanged -= StartVisibilityChanged;
                startMotion?.Stop();
                startPressMotion?.Stop();
            };
        }

        private void ResetStartVisual()
        {
            startMotion?.Stop();
            startPressMotion?.Stop();
            StartIconScale.ScaleX = StartIconScale.ScaleY = Windows11StartButton.IsPressed ? 0.8 : 1;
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
                AnimateStartPress(Windows11StartButton.IsPressed);

            // Button releases before invoking its command. Let the menu visibility
            // event select the pressed-to-open segment during this input turn.
            if (property == ButtonBase.IsPressedProperty && !Windows11StartButton.IsPressed)
            {
                _ = Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal, RefreshStartVisual);
                return;
            }
            RefreshStartVisual();
        }

        private void AnimateStartPress(bool pressed)
        {
            // Sample before stopping so a quick release reverses from the current size.
            double current = StartIconScale.ScaleX;
            double target = pressed ? 0.8 : 1;
            startPressMotion?.Stop();
            StartIconScale.ScaleX = StartIconScale.ScaleY = target;
            if (!motionSettings.AnimationsEnabled || current == target) return;

            startPressMotion = new Storyboard { FillBehavior = FillBehavior.Stop };
            foreach (string axis in new[] { "ScaleX", "ScaleY" })
            {
                var animation = new DoubleAnimation
                {
                    From = current,
                    To = target,
                    Duration = new Duration(TimeSpan.FromMilliseconds(pressed ? 70 : 180))
                };
                if (!pressed) animation.EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut };
                Storyboard.SetTarget(animation, StartIconScale);
                Storyboard.SetTargetProperty(animation, axis);
                startPressMotion.Children.Add(animation);
            }
            startPressMotion.Begin();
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
