using System;
using System.Timers;
using factoryos_10x_shell.Library.Services.Environment;

namespace factoryos_10x_shell.Services.Environment
{
    internal class TimeService : ITimeService, IDisposable
    {
        private readonly Timer updateCheck;
        private string lastClockText;

        public string ClockFormat { get; set; }
        public string DateFormat { get; set; }

        public TimeService()
        {
            ClockFormat = "t";
            DateFormat = "d";
            lastClockText = FormatTime(DateTime.Now);

            // The clock only displays minutes. The previous 10 ms interval
            // woke a ThreadPool worker 100 times per second for the lifetime
            // of the Shell merely to check whether DateTime.Second changed.
            // Besides wasting CPU, those periodic wakeups showed up as small
            // pointer/composition hitches on Xbox.
            updateCheck = new Timer(1000)
            {
                AutoReset = true
            };
            updateCheck.Elapsed += UpdateCheck_Elapsed;

            updateCheck.Start();
        }

        public string FormatTime(DateTime time) => time.ToString(ClockFormat, ShellText.FormattingCulture);

        private void UpdateCheck_Elapsed(object sender, ElapsedEventArgs e)
        {
            string clockText = FormatTime(DateTime.Now);
            if (string.Equals(lastClockText, clockText, StringComparison.Ordinal)) return;
            lastClockText = clockText;
            UpdateClockBinding?.Invoke(this, EventArgs.Empty);
        }

        public event EventHandler UpdateClockBinding;

        public void Dispose()
        {
            updateCheck.Stop();
            updateCheck.Elapsed -= UpdateCheck_Elapsed;
            updateCheck.Dispose();
        }
    }
}
