# Makes an installer for Windows with the WiX toolset (`dotnet tool install
# --global wix`), from an archive that `make dist` has made:
#
#     packaging/windows/build-msi.ps1 -Archive build/axon-2.0.0-x86_64-pc-windows-gnu.tar.gz
param(
    [Parameter(Mandatory = $true)]
    [string] $Archive
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$archivePath = (Resolve-Path $Archive).Path
if ((Split-Path $archivePath -Leaf) -notmatch '^axon-(\d+\.\d+\.\d+)[^/]*-(x86_64|aarch64)-pc-windows-gnu\.tar\.gz$') {
    throw "'$Archive' is not an archive of AXON for Windows"
}
$version = $Matches[1]
$architecture = if ($Matches[2] -eq "aarch64") { "arm64" } else { "x64" }
$output = $archivePath -replace '\.tar\.gz$', '.msi'

$workDir = Join-Path ([System.IO.Path]::GetTempPath()) "axon-msi-$PID"
New-Item -ItemType Directory -Force -Path $workDir | Out-Null
try {
    tar -xzf $archivePath -C $workDir
    $root = (Get-ChildItem -LiteralPath $workDir -Directory)[0].FullName
    # the tools are the same program under other names
    foreach ($tool in "axc", "axfmt", "axlint", "axbuild", "axpkg", "axls", "axrepl", "axup") {
        Copy-Item (Join-Path $root "bin\axon.exe") (Join-Path $root "bin\$tool.exe")
    }
    $source = [System.Security.SecurityElement]::Escape($root)
    $wxs = Join-Path $workDir "axon.wxs"
    @"
<Wix xmlns="http://wixtoolset.org/schemas/v4/wxs">
  <Package
      Name="AXON"
      Manufacturer="Marcel R."
      Version="$version"
      UpgradeCode="A3C7A50E-AE8D-47C7-9A9F-5E00E76036A1"
      Scope="perMachine">
    <MajorUpgrade DowngradeErrorMessage="A newer version of AXON is already installed." />
    <MediaTemplate EmbedCab="yes" />
    <StandardDirectory Id="ProgramFiles64Folder">
      <Directory Id="INSTALLFOLDER" Name="AXON" />
    </StandardDirectory>
    <ComponentGroup Id="Payload" Directory="INSTALLFOLDER">
      <Files Include="$source\**" />
    </ComponentGroup>
    <Component Id="PathEnvironment" Directory="INSTALLFOLDER" Guid="*">
      <RegistryValue Root="HKLM" Key="Software\AXON" Name="InstallDir" Value="[INSTALLFOLDER]" Type="string" KeyPath="yes" />
      <Environment Id="AddAxonToPath" Name="PATH" Value="[INSTALLFOLDER]bin" Permanent="no" Part="last" Action="set" System="yes" />
    </Component>
    <Feature Id="Main" Title="AXON" Level="1">
      <ComponentGroupRef Id="Payload" />
      <ComponentRef Id="PathEnvironment" />
    </Feature>
  </Package>
</Wix>
"@ | Set-Content -LiteralPath $wxs -Encoding UTF8
    wix build $wxs -arch $architecture -out $output
    if ($LASTEXITCODE -ne 0) { throw "wix has failed" }
    Write-Host "built $output"
}
finally {
    Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
}
