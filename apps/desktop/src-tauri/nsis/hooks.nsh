!macro NSIS_HOOK_PREINSTALL
  ExecWait '"$SYSDIR\taskkill.exe" /F /IM desklens-desktop.exe'
  ExecWait '"$SYSDIR\taskkill.exe" /F /IM DeskLens.exe'
  ExecWait '"$SYSDIR\net.exe" stop FrameServer /y'
  ExecWait '"$SYSDIR\net.exe" stop FrameServerMonitor /y'

  Delete "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"
  Rename "$INSTDIR\resources\DeskLensVirtualCameraSource.dll" "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"
  Delete /REBOOTOK "$INSTDIR\resources\DeskLensVirtualCameraSource.dll.old"

  Delete "$INSTDIR\resources\desklens_vcam.dll.old"
  Rename "$INSTDIR\resources\desklens_vcam.dll" "$INSTDIR\resources\desklens_vcam.dll.old"
  Delete /REBOOTOK "$INSTDIR\resources\desklens_vcam.dll.old"
!macroend

!macro NSIS_HOOK_POSTINSTALL
  CreateDirectory "$COMMONAPPDATA\DeskLens"
  ExecWait 'icacls "$COMMONAPPDATA\DeskLens" /grant "*S-1-5-32-545:(OI)(CI)M" "*S-1-5-19:(OI)(CI)R" /T /Q'
  ExecWait '"$SYSDIR\regsvr32.exe" /s "$INSTDIR\resources\DeskLensVirtualCameraSource.dll"'
  ExecWait 'netsh advfirewall firewall delete rule name="DeskLens Local Host"'
  ExecWait 'netsh advfirewall firewall delete rule name="DeskLens Discovery"'
  ExecWait 'netsh advfirewall firewall add rule name="DeskLens Local Host" dir=in action=allow protocol=TCP localport=9886 profile=private'
  ExecWait 'netsh advfirewall firewall add rule name="DeskLens Discovery" dir=in action=allow protocol=UDP localport=9887 profile=private'
!macroend

!macro NSIS_HOOK_PREUNINSTALL
  ExecWait '"$SYSDIR\taskkill.exe" /F /IM desklens-desktop.exe'
  ExecWait '"$SYSDIR\taskkill.exe" /F /IM DeskLens.exe'
  ExecWait '"$SYSDIR\net.exe" stop FrameServer /y'
  ExecWait '"$SYSDIR\net.exe" stop FrameServerMonitor /y'
  ExecWait '"$SYSDIR\regsvr32.exe" /s /u "$INSTDIR\resources\DeskLensVirtualCameraSource.dll"'
  ExecWait 'netsh advfirewall firewall delete rule name="DeskLens Local Host"'
  ExecWait 'netsh advfirewall firewall delete rule name="DeskLens Discovery"'
!macroend
