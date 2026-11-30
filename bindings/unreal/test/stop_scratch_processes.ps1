# stop_scratch_processes.ps1 - stop what a timed-out launch of run_unreal_tests.cmake left running.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File stop_scratch_processes.ps1
#       -Under <scratch project folder> [-Names UnrealEditor-Cmd.exe,BwaTestHost.exe]
#
# CMake's execute_process TIMEOUT kills the process it started, which is cmd.exe. The editor that
# cmd.exe started lives on, and holds the scratch project and the UnrealBuildTool mutex, so the next
# run hangs or fails for a reason that has nothing to do with it.
#
# A process is stopped only when BOTH hold:
#   - its image name is one of -Names, and
#   - its command line contains the scratch folder's path followed by a separator.
# The second is what keeps every other Unreal process out of reach, an editor the user has open on
# another project included: its command line does not name the scratch folder. The trailing
# separator keeps '...\host' from matching '...\host-nd'. Each match is stopped with its child
# processes (taskkill /T), which are the editor's own helpers.
#
# Prints one line per process it stops. Exit 0 when none is left, 1 when one survived, 2 on a bad
# argument. ASCII only: Windows PowerShell 5.1 reads a script without a byte-order mark as ANSI.
param(
    [Parameter(Mandatory = $true)][string]$Under,
    [string]$Names = 'UnrealEditor-Cmd.exe'
)

$ErrorActionPreference = 'Stop'

# A short or relative needle could match processes that are not the suite's. Refuse it.
$root = $Under.Trim().TrimEnd('\', '/').Replace('/', '\')
if ($root.Length -lt 8 -or -not [System.IO.Path]::IsPathRooted($root)) {
    Write-Output "stop_scratch_processes: -Under must be the full path of the scratch project folder, got '$Under'"
    exit 2
}
$needle = $root + '\'
$wanted = @($Names.Split(',') | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' })
if ($wanted.Count -eq 0) {
    Write-Output 'stop_scratch_processes: -Names is empty'
    exit 2
}

function Get-ScratchProcess {
    Get-CimInstance Win32_Process | Where-Object {
        ($wanted -contains $_.Name) -and $_.CommandLine -and
        ($_.CommandLine.Replace('/', '\').IndexOf($needle, [System.StringComparison]::OrdinalIgnoreCase) -ge 0)
    }
}

$found = @(Get-ScratchProcess)
foreach ($p in $found) {
    Write-Output ("stop_scratch_processes: stopping {0} (pid {1})" -f $p.Name, $p.ProcessId)
    # A process that exited between the query and this line is not an error.
    $ErrorActionPreference = 'Continue'
    & taskkill.exe /F /T /PID $p.ProcessId 2>$null | Out-Null
    $ErrorActionPreference = 'Stop'
}

# taskkill returns before the process object is gone, and the next run needs it gone.
$deadline = (Get-Date).AddSeconds(20)
$left = @(Get-ScratchProcess)
while ($left.Count -gt 0 -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    $left = @(Get-ScratchProcess)
}
foreach ($p in $left) {
    Write-Output ("stop_scratch_processes: STILL RUNNING: {0} (pid {1})" -f $p.Name, $p.ProcessId)
}
if ($left.Count -gt 0) { exit 1 }
exit 0
