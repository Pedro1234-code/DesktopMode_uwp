using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Windows.Storage;

namespace factoryos_10x_shell.Services.Files
{
    internal static partial class ArchiveService
    {
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate long ArchiveCallback(IntPtr state, int operation, IntPtr data, long a, long b);

        [DllImport("Win32Bridge.Runtime.dll", ExactSpelling = true, CharSet = CharSet.Unicode)]
        private static extern int FilesExtract7Zip(int format, int test, string password,
            ArchiveCallback callback, IntPtr state);

        private static bool TrySevenZip(StorageFile file, StorageFolder destination, string password,
            IProgress<ArchiveProgress> progress, CancellationToken token, List<StorageFile> completed, bool test)
        {
            string extension = file.FileType.ToLowerInvariant();
            if (IntPtr.Size != 8 || (extension != ".rar" && extension != ".7z")) return false;
            using (var input = file.OpenStreamForReadAsync().GetAwaiter().GetResult())
            {
                if (!input.CanSeek) return false;
                int format = 7;
                if (extension == ".rar")
                {
                    // RAR5 has a distinct handler from RAR 1.5 through 4.x.
                    input.Position = 6;
                    format = input.ReadByte() == 1 ? 0xcc : 3;
                    input.Position = 0;
                }
                var session = new ExtractionSession(input, destination, progress, token, completed);
                var handle = GCHandle.Alloc(session);
                try
                {
                    int result;
                    try
                    {
                        result = FilesExtract7Zip(format, test ? 1 : 0, password, DispatchArchive, GCHandle.ToIntPtr(handle));
                    }
                    catch (Exception ex) when (ex is DllNotFoundException || ex is EntryPointNotFoundException ||
                                               ex is BadImageFormatException)
                    {
                        Services.Helpers.ShellDiagnostics.RecordException("Loading 7-Zip, using SharpCompress", ex);
                        return false;
                    }
                    token.ThrowIfCancellationRequested();
                    if (session.Error != null) throw session.Error;
                    switch (result)
                    {
                        case 0: return true;
                        case -1:
                            Debug.WriteLine("7-Zip handler unavailable or archive not recognized. Using SharpCompress.");
                            return false;
                        case -2: throw new ArchivePasswordRequiredException(null);
                        case 1: throw new InvalidDataException("Unsupported compression method.");
                        case 3: throw new InvalidDataException("Archive CRC check failed.");
                        case 5: throw new InvalidDataException("Unexpected end of archive.");
                        default: throw new InvalidDataException("7-Zip could not read the archive (" + result + ").");
                    }
                }
                finally
                {
                    handle.Free();
                    session.Finish(false);
                }
            }
        }

        private static long DispatchArchive(IntPtr state, int operation, IntPtr data, long a, long b)
        {
            var session = (ExtractionSession)GCHandle.FromIntPtr(state).Target;
            try { return session.Process(operation, data, a, b); }
            catch (Exception ex)
            {
                Interlocked.CompareExchange(ref session.Error, ex, null);
                return -1;
            }
        }

        private sealed class ExtractionSession
        {
            private readonly Stream input;
            private readonly StorageFolder root;
            private readonly IProgress<ArchiveProgress> progress;
            private readonly CancellationToken token;
            private readonly List<StorageFile> completed;
            private readonly byte[] readBuffer = new byte[262144];
            private readonly byte[] writeBuffer = new byte[262144];
            private readonly Stopwatch clock = Stopwatch.StartNew();
            private long lastReport = -1000;
            private volatile string item = "";
            private StorageFile pending;
            private Stream output;
            internal Exception Error;

            internal ExtractionSession(Stream source, StorageFolder folder, IProgress<ArchiveProgress> reporter,
                CancellationToken cancellation, List<StorageFile> files)
            {
                input = source;
                root = folder;
                progress = reporter;
                token = cancellation;
                completed = files;
            }

            internal long Process(int operation, IntPtr data, long a, long b)
            {
                token.ThrowIfCancellationRequested();
                switch (operation)
                {
                    case 0:
                        int read = input.Read(readBuffer, 0, (int)Math.Min(a, readBuffer.Length));
                        Marshal.Copy(readBuffer, 0, data, read);
                        return read;
                    case 1:
                        return input.Seek(a, (SeekOrigin)b);
                    case 2:
                        for (long offset = 0; offset < a;)
                        {
                            token.ThrowIfCancellationRequested();
                            int count = (int)Math.Min(a - offset, writeBuffer.Length);
                            Marshal.Copy(new IntPtr(data.ToInt64() + offset), writeBuffer, 0, count);
                            output.Write(writeBuffer, 0, count);
                            offset += count;
                        }
                        return a;
                    case 3:
                        item = NormalizeEntryPath(Marshal.PtrToStringUni(data, checked((int)a)));
                        if (b != 0)
                        {
                            EnsureFolderAsync(root, item).GetAwaiter().GetResult();
                            return 0;
                        }
                        if (item.Length == 0) throw new InvalidDataException("Missing file name.");
                        var parent = EnsureFolderAsync(root, ParentPath(item)).GetAwaiter().GetResult();
                        pending = parent.CreateFileAsync(EntryName(item), CreationCollisionOption.GenerateUniqueName)
                            .AsTask().GetAwaiter().GetResult();
                        output = pending.OpenStreamForWriteAsync().GetAwaiter().GetResult();
                        return 0;
                    case 4:
                        Finish(a == 0);
                        return 0;
                    case 5:
                        lock (clock)
                            ReportProgress(progress, item, (ulong)a, (ulong)b, clock, ref lastReport, false);
                        return 0;
                    default: throw new InvalidOperationException();
                }
            }

            internal void Finish(bool success)
            {
                var stream = output;
                output = null;
                bool closed = false;
                try
                {
                    stream?.Dispose();
                    closed = true;
                }
                finally
                {
                    if (pending != null)
                    {
                        if (success && closed) completed.Add(pending);
                        else RemoveExtractedFile(pending);
                        pending = null;
                    }
                }
            }
        }
    }
}
