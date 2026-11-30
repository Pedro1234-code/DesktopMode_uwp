#pragma once
#include "Bridge/GuestConsole.h"
namespace {
BOOL WINAPI FixtureConsoleHandler(DWORD){return TRUE;}
bool ValidateConsoleBufferFixtures(){
    using namespace Win32Bridge::Bridge;
    GuestConsoleContext console;DWORD error=0,done=0;if(!console.Allocate(65001,&error))return false;
    HANDLE output=console.GetStandard(static_cast<DWORD>(-11),&error);
    console.SetSize(8,4);ConsoleBufferInfo info{};
    if(!console.ScreenInfo(output,&info,&error)||info.size.x!=8||info.size.y!=4)return false;
    if(!console.Cursor(output,{3,2},&error)||!console.Attributes(output,0x1e,&error)||!console.ScreenInfo(output,&info,&error)||info.cursor.x!=3||info.cursor.y!=2||info.attributes!=0x1e)return false;
    if(console.Cursor(output,{-1,0},&error)||error!=ERROR_INVALID_PARAMETER)return false;
    if(!console.Fill(output,L'z',false,4,{7,3},&done,&error)||done!=1)return false;
    if(!console.ScreenInfo(output,&info,&error)||info.cursor.x!=3||info.cursor.y!=2)return false;
    auto transcript=console.DrainOutput();if(transcript.find(L"\x1b[3;4H")==std::wstring::npos)return false;
    ConsoleBuffer screen;screen.Resize(8,4);screen.Write(L"ABCDE",5);
    // The same overlap/clip contracts are checked against hidden Windows
    // console buffers in Test-ConsoleBuffer.py; these inspect real bridge cells.
    if(screen.cursor.x!=5||screen.cells[0].character!=L'A')return false;
    if(!console.Attributes(output,7,&error)||!console.Cursor(output,{0,0},&error)||!console.Write(output,L"ABCDE",5,&error)||
       !console.Scroll(output,{0,0,3,0},nullptr,{1,0},{L'_',7},&error))return false;
    transcript=console.DrainOutput();if(transcript.find(L"_ABCD")==std::wstring::npos)return false;
    if(!console.SetControlHandler(&FixtureConsoleHandler,true))return false;
    bool ignored=false;auto handlers=console.ControlHandlers(&ignored);
    if(ignored||handlers.size()!=1||handlers[0]!=&FixtureConsoleHandler)return false;
    if(!console.SetControlHandler(nullptr,true)||!console.SetControlHandler(&FixtureConsoleHandler,false))return false;
    handlers=console.ControlHandlers(&ignored);if(!ignored||!handlers.empty())return false;
    if(!console.FeedInput(std::wstring(1,3)))return false;DWORD code=99;
    return console.TakeControl(&code)&&code==0&&!console.TakeControl(&code);
}
}
