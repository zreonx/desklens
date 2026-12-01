!include "LogicLib.nsh"

!macro DESKLENS_EXEC_HIDDEN CMD
  nsExec::Exec '${CMD}'
  Pop $0
!macroend

!macro NSIS_HOOK_PREINSTALL
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\taskkill.exe" /F /IM desklens-desktop.exe'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\taskkill.exe" /F /IM DeskLens.exe'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\net.exe" stop FrameServer /y'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\net.exe" stop FrameServerMonitor /y'

  Delete "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"
  Rename "$INSTDIR\resources\DeskLensVirtualCameraSource.dll" "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"
  Delete /REBOOTOK "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"

  Delete "$INSTDIR\resources\desklens_vcam.dll.old"
  Rename "$INSTDIR\resources\desklens_vcam.dll" "$INSTDIR\resources\desklens_vcam.dll.old"
  Delete /REBOOTOK "$INSTDIR\resources\desklens_vcam.dll.old"
!macroend

!macro NSIS_HOOK_POSTINSTALL
  CreateDirectory "$COMMONAPPDATA\DeskLens"
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\icacls.exe" "$COMMONAPPDATA\DeskLens" /grant "*S-1-5-32-545:(OI)(CI)M" "*S-1-5-19:(OI)(CI)R" /T /Q'
  ExecWait '"$SYSDIR\regsvr32.exe" /s "$INSTDIR\resources\DeskLensVirtualCameraSource.dll"'
  ${If} ${FileExists} "$INSTDIR\resources\mic-driver\desklens_mic.sys"
    ${AndIf} ${FileExists} "$INSTDIR\resources\desklens_mic_install.exe"
    !insertmacro DESKLENS_EXEC_HIDDEN '"$INSTDIR\resources\desklens_mic_install.exe" install "$INSTDIR\resources\mic-driver\desklens_mic.inf"'
  ${EndIf}
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall delete rule name="DeskLens Local Host"'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall delete rule name="DeskLens Discovery"'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall add rule name="DeskLens Local Host" dir=in action=allow protocol=TCP localport=9886 profile=private'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall add rule name="DeskLens Discovery" dir=in action=allow protocol=UDP localport=9887 profile=private'

  ; Make uninstalling 1-click silent (no wizard UI, no CMD popups)
  WriteRegStr HKLM "${UNINSTKEY}" "UninstallString" '$\"$INSTDIR\uninstall.exe$\" /S'
  WriteRegStr HKLM "${UNINSTKEY}" "QuietUninstallString" '$\"$INSTDIR\uninstall.exe$\" /S'
!macroend

!macro NSIS_HOOK_PREUNINSTALL
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\taskkill.exe" /F /IM desklens-desktop.exe'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\taskkill.exe" /F /IM DeskLens.exe'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\net.exe" stop FrameServer /y'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\net.exe" stop FrameServerMonitor /y'
  ExecWait '"$SYSDIR\regsvr32.exe" /s /u "$INSTDIR\resources\DeskLensVirtualCameraSource.dll"'
  ${If} ${FileExists} "$INSTDIR\resources\desklens_mic_install.exe"
    !insertmacro DESKLENS_EXEC_HIDDEN '"$INSTDIR\resources\desklens_mic_install.exe" uninstall'
  ${EndIf}
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall delete rule name="DeskLens Local Host"'
  !insertmacro DESKLENS_EXEC_HIDDEN '"$SYSDIR\netsh.exe" advfirewall firewall delete rule name="DeskLens Discovery"'
!macroend

!macro NSIS_HOOK_POSTUNINSTALL
  SetAutoClose true
!macroend
