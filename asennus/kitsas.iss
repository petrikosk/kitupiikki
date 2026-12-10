; Kitsas (MCP-build) – Inno Setup -asennusohjelma
;
; Muokattu versio Kitsaasta. Kitsas Oy ei tarjoa mitään tukea tälle muokatulle ohjelmistolle.
; Asentuu Kitsas-kansioon; jos koneella on alkuperäinen Kitsas, poista se ensin. Käännös (CI tekee tämän):
;   iscc /DAppVersion=1.2.3 /DSourceDir=..\dist\Kitsas /DOutputDir=..\dist asennus\kitsas.iss

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\dist\Kitsas"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif

#define AppName "Kitsas"
#define AppExe "kitsas.exe"

[Setup]
AppId={{81A9F168-7974-4001-B796-D48D92EE6167}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion} (muokattu versio, MCP-build)
AppPublisher=petrikosk/kitupiikki (MCP-build)
AppPublisherURL=https://github.com/petrikosk/kitupiikki
AppSupportURL=https://github.com/petrikosk/kitupiikki
AppComments=Muokattu versio Kitsas-kirjanpito-ohjelmasta, jossa on MCP-palvelin tekoälyavustajia varten. Kitsas Oy ei tarjoa mitään tukea tälle muokatulle ohjelmistolle.
DefaultDirName={autopf}\Kitsas
DefaultGroupName=Kitsas
DisableProgramGroupPage=yes
LicenseFile=..\LICENSE
OutputDir={#OutputDir}
OutputBaseFilename=kitsas-{#AppVersion}-asennus
SetupIconFile=..\kitsas\kitsas.ico
UninstallDisplayIcon={app}\{#AppExe}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog
CloseApplications=yes

[Languages]
Name: "fi"; MessagesFile: "compiler:Languages\Finnish.isl"
Name: "en"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExe}"
Name: "{group}\{cm:UninstallProgram,{#AppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent
