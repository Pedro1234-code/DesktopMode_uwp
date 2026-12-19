// Included by MsvcrtShims.cpp after CrtStdioShims.inl.
namespace Win32Bridge { namespace Bridge { namespace I386 {
    HANDLE DescriptorHandle(int fd)
    {
        return reinterpret_cast<HANDLE>(BridgeGetOsfHandle(fd));
    }

    LONGLONG InvokeIo(std::wstring_view name, const DWORD* a, IoRequest& q)
    {
        auto io = CurrentCrtStdio();
        if (!io) { q.error = EBADF; return -1; }
        const int saved = errno;
        errno = 0;
        auto dispatch = [&]() -> LONGLONG {
            const int fd = int(a[1]);
            if (name == L"_read") return BridgeReadDescriptor(fd, q.buffer, a[3]);
            if (name == L"_write") return BridgeWriteDescriptor(fd, q.buffer, a[3]);
            if (name == L"_commit") return BridgeCommit(fd);
            if (name == L"_isatty") return BridgeIsatty(fd);
            if (name == L"_setmode") return BridgeSetMode(fd, a[2]);
            if (name == L"_close") return BridgeCloseDescriptor(fd);
            if (name == L"_dup") return BridgeDupDescriptor(fd);
            if (name == L"_dup2") return BridgeDup2Descriptor(fd, a[2]);
            if (name == L"_eof") return BridgeEof(fd);
            if (name == L"_tell") return BridgeTell(fd);
            if (name == L"_telli64") return BridgeTell64(fd);
            if (name == L"_filelength") return BridgeFileLength(fd);
            if (name == L"_filelengthi64") return BridgeFileLength64(fd);
            if (name == L"_lseek") return BridgeLSeek(fd, LONG(a[2]), a[3]);
            const auto distance = LONGLONG((ULONGLONG(a[3]) << 32) | a[2]);
            if (name == L"_lseeki64") return BridgeLSeek64(fd, distance, a[4]);
            if (name == L"_flushall") return io->FlushAll(true);
            if (name == L"__acrt_iob_func") { q.stream = io->Standard(a[1]); return q.stream ? 0 : -1; }
            if (q.mode)
            {
                if (!q.path) q.stream = io->Attach(fd, q.mode, q.commit);
                else
                {
                    const auto state = CurrentCrt();
                    const int mask = state ? static_cast<int>(::InterlockedCompareExchange(
                        reinterpret_cast<volatile LONG*>(&state->fileCreationMask), 0, 0)) : 0;
                    const bool secure = name == L"fopen_s" || name == L"_wfopen_s";
                    q.stream = io->Open(q.path, q.mode, secure ? _SH_SECURE : _SH_DENYNO, q.defaultMode, mask, q.commit);
                }
                return q.stream ? 0 : -1;
            }
            auto s = q.stream;
            if (name == L"fflush") return io->Flush(s);
            if (name == L"fclose") { q.stream = nullptr; return io->Close(s); }
            if (name == L"_fileno") return io->Descriptor(s);
            if (name == L"fread") return io->Read(q.buffer, a[2], a[3], s);
            if (name == L"fwrite") return io->Write(q.buffer, a[2], a[3], s);
            if (name == L"fseek") return io->Seek(s, LONG(a[2]), a[3]);
            if (name == L"_fseeki64") return io->Seek(s, distance, a[4]);
            if (name == L"ftell") return BridgeStdioTell(static_cast<FILE*>(s));
            if (name == L"_ftelli64") return io->Tell(s);
            if (name == L"fgetpos") return BridgeStdioGetPosition(static_cast<FILE*>(s), static_cast<LONGLONG*>(q.buffer));
            if (name == L"fsetpos") return BridgeStdioSetPosition(static_cast<FILE*>(s), static_cast<LONGLONG*>(q.buffer));
            if (name == L"rewind") { io->Rewind(s); return 0; }
            if (name == L"clearerr") { io->ClearError(s); return 0; }
            if (name == L"feof") return io->Eof(s);
            if (name == L"ferror") return io->Error(s);
            if (name == L"fgets") return io->GetLine(static_cast<char*>(q.buffer), a[2], s) ? a[1] : 0;
            if (name == L"fgetws") return io->GetWideLine(static_cast<wchar_t*>(q.buffer), a[2], s) ? a[1] : 0;
            if (name == L"puts") return io->PutLine(static_cast<char*>(q.buffer), s);
            if (name == L"_putws") return io->PutWideLine(static_cast<wchar_t*>(q.buffer), s);
            if (name == L"fputs") return io->PutString(static_cast<char*>(q.buffer), s);
            if (name == L"fputws") return io->PutWideString(static_cast<wchar_t*>(q.buffer), s);
            if (name == L"getchar" || name == L"fgetc" || name == L"getc") return io->GetByte(s);
            if (name == L"getwchar" || name == L"fgetwc" || name == L"getwc") return io->GetWide(s);
            if (name == L"putchar" || name == L"fputc" || name == L"putc") return io->PutByte(fd, s);
            if (name == L"putwchar" || name == L"fputwc" || name == L"putwc") return io->PutWide(WORD(a[1]), s);
            if (name == L"ungetc") return io->UngetByte(fd, s);
            if (name == L"ungetwc") return io->UngetWide(WORD(a[1]), s);
            errno = EINVAL;
            return -1;
        };
        const auto result = dispatch();
        q.error = errno;
        errno = saved;
        if (q.stream)
        {
            const auto header = static_cast<const CrtLegacyFile*>(q.stream);
            q.flags = header->flags;
            q.descriptor = header->descriptor;
        }
        return result;
    }
}}}
