ZQWL USB-CANFD Optional Runtime Library (x64 zlgcan.dll)
=============================================================

Source:
  ZQWL USB-CANFD SDK V1.20 ("zlgcan 二次开发库\二次开发库\x64\zlgcan.dll")

Binary details:
  Architecture : x86-64 (PE32+)
  File size    : 107,520 bytes
  SHA-256      : A7265C680E57471F4E577E4482CF0DDE8AC82E53575C23B45FBFE0A8ED1695AA

Integration policy:
  EmbeddedDebugTerminal.exe does NOT link zlgcan.lib at build time and has zero
  static import dependency on zlgcan.dll. When a CAN/CANFD channel uses
  driverMode == "zlgcan", ZlgCanDllTransport loads `<exeDir>\drivers\zlgcan.dll`
  dynamically via LoadLibraryExW at runtime. Channels in "native" USB-CDC
  protocol mode do not require zlgcan.dll.
