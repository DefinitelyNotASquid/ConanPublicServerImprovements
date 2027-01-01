# Builds out\ConanEconomyDatabase.dll. Needs the .NET 10 SDK and Visual Studio's "Desktop development with C++".
# -LibraryPath: folders with the Microsoft C++ and Windows libraries, when Visual Studio's own setup isn't complete.
param([string]$LinkerPath, [string]$LibraryPath)
$ErrorActionPreference = 'Stop'
$extra = @()
if ($LibraryPath) {
    $env:PATH = "$LinkerPath;$env:PATH"
    $env:LIB = $LibraryPath
    $extra += '-p:IlcUseEnvironmentalTools=true'
}
$stage = Join-Path $PSScriptRoot '..\out\database'
dotnet publish (Join-Path $PSScriptRoot 'ConanEconomyDatabase') -c Release -r win-x64 -p:NativeLib=Shared -p:SelfContained=true @extra -o $stage -v q -nologo
if ($LASTEXITCODE) { throw 'Build failed' }
$dll = Join-Path $PSScriptRoot '..\out\ConanEconomyDatabase.dll'
Copy-Item (Join-Path $stage 'ConanEconomyDatabase.dll') $dll -Force
Get-FileHash $dll -Algorithm SHA256 | Format-List Path, Hash
