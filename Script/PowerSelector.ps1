<#
.SYNOPSIS
    Battery tray icon that switches Windows power plans.

.DESCRIPTION
    Adds a battery icon to the notification area (system tray).
    - Click the icon: menu with every power plan, the active one is checked.
    - Hover the icon: tooltip shows the name of the active power plan
      and the battery charge, if the machine has a battery.

.EXAMPLE
    pwsh.exe -STA -File .\PowerSelector.ps1

.NOTES
    Requires PowerShell 7 (pwsh) and PowerSelector.Native.dll next to this script.
    The script hides its own console window and keeps running in the notification area.
    Exit through the tray menu, or stop the pwsh process.
#>

[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# WinForms needs a single-threaded apartment.
if ([Threading.Thread]::CurrentThread.GetApartmentState() -ne [Threading.ApartmentState]::STA) {
    throw 'STA required. Start with: pwsh.exe -STA -File .\PowerSelector.ps1'
}

# The P/Invoke declarations live in PowerSelector.Native.dll (see Build-NativeDll.ps1 next to
# this script). Loading that assembly avoids Add-Type compiling C# at startup: the compiler and
# its assemblies stay in memory for the life of the process and cost ~30 MB.
if ($PSVersionTable.PSEdition -ne 'Core') {
    throw 'PowerShell 7 required: PowerSelector.Native.dll is a .NET assembly and Windows PowerShell 5.1 cannot load it. Start with pwsh.exe.'
}
$nativeDll = Join-Path $PSScriptRoot 'PowerSelector.Native.dll'
if (-not (Test-Path -LiteralPath $nativeDll)) {
    throw "Missing $nativeDll. Keep PowerSelector.Native.dll next to this script."
}
Add-Type -Path $nativeDll

# The PowerShell host is DPI unaware, so Windows bitmap-scales every window it owns and the
# menu text turns blurry at 125% or 150%. This must run before the first window is created.
[void][PowerSelector.Native]::SetProcessDPIAware()

# Only one tray icon per session.
$mutex = New-Object System.Threading.Mutex($false, 'Local\PowerSelectorTray')
if (-not $mutex.WaitOne(0)) { return }

try {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing

    $script:tray = $null
    $script:timer = $null
    $script:context = $null
    $script:menu = $null
    $script:showTimer = $null
    $script:menuWatch = $null
    $script:menuClosedAt = [datetime]::MinValue
    $script:boldFont = $null
    $script:trimTimer = $null
    $script:lastState = ''
    $script:lightTaskbar = $false

    $script:guidPattern = '[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}'
    # Language independent: "<guid>  (Name) *" on any line of "powercfg /list".
    $script:planLine = [regex]('(?m)^.*?(' + $script:guidPattern + ')\s+\((.*?)\)\s*(\*)?\s*$')

    function Get-ActivePlan {
        $out = (powercfg.exe /getactivescheme 2>$null) -join ' '
        $guid = if ($out -match $script:guidPattern) { $Matches[0].ToLowerInvariant() } else { '' }
        $name = if ($out -match '\((.*?)\)') { $Matches[1] } else { $out.Trim() }
        [pscustomobject]@{ Guid = $guid; Name = $name }
    }

    # Menu text only. The real plan name is still used for matching and in the tooltip, and
    # powercfg is always called with the GUID, so renaming here cannot break switching.
    # "Ryzen.?" matches both "Ryzen(TM)" and the "RyzenT" that powercfg prints when the
    # trademark sign cannot be encoded in the console code page.
    function Get-PlanLabel {
        param([string]$Name)

        switch -Regex ($Name) {
            '^AMD Ryzen.?\s*Balanced$' { return 'AMD Balanced' }
            '^AMD Ryzen.?\s*High Performance$' { return 'AMD High' }
            '^High performance$' { return 'High' }
            '^Ultimate Performance$' { return 'Ultimate' }
        }
        $Name
    }

    # Menu group number, read from the label before the duplicate suffix is added.
    function Get-PlanGroup {
        param([string]$Label)

        switch -Regex ($Label) {
            '^Ultimate' { return 0 }
            'High$' { return 1 }
            'Balanced' { return 2 }
            '^Power saver' { return 3 }
        }
        4
    }

    function Get-PowerPlans {
        $text = (@(powercfg.exe /list 2>$null) -join "`n")
        $active = Get-ActivePlan
        $plans = foreach ($m in $script:planLine.Matches($text)) {
            $guid = $m.Groups[1].Value.ToLowerInvariant()
            [pscustomobject]@{
                Guid   = $guid
                Name   = $m.Groups[2].Value
                Active = ($guid -eq $active.Guid) -or $m.Groups[3].Success
                Label  = (Get-PlanLabel $m.Groups[2].Value)
            }
        }
        # Windows can hold two plans with the same name but different GUIDs, and two different
        # plans can shorten to the same label. Mark those with a short GUID suffix.
        $dupes = @($plans | Group-Object Label | Where-Object Count -gt 1 | ForEach-Object Name)
        foreach ($p in $plans) {
            $p | Add-Member -NotePropertyName Group -NotePropertyValue (Get-PlanGroup $p.Label)
            if ($dupes -contains $p.Label) { $p.Label = '{0}  [{1}]' -f $p.Label, $p.Guid.Substring(0, 4) }
        }
        # Menu order: Ultimate, the two High plans, the Balanced plans, the rest, Power saver.
        # Concatenated buckets keep the powercfg order inside each group and are stable,
        # unlike Sort-Object in Windows PowerShell.
        foreach ($group in 0..4) {
            @($plans | Where-Object { $_.Group -eq $group })
        }
    }

    function Get-BatteryState {
        # GetSystemPowerStatus through WinForms instead of a Get-CimInstance Win32_Battery
        # query: same charge and AC state, no WMI query per refresh. PowerShell 7 loads the
        # CIM modules at startup anyway, so this saves work, not module memory.
        $power = [System.Windows.Forms.SystemInformation]::PowerStatus
        if ($power.BatteryChargeStatus -eq [System.Windows.Forms.BatteryChargeStatus]::NoSystemBattery) {
            return [pscustomobject]@{ Present = $false; Percent = -1; Charging = $false }
        }
        # BatteryLifePercent is 2.55 (255 / 100) when Windows does not know the charge.
        $percent = [int][Math]::Round($power.BatteryLifePercent * 100)
        if ($percent -gt 100) { $percent = -1 }
        [pscustomobject]@{
            Present  = $true
            Percent  = $percent
            Charging = ($power.PowerLineStatus -eq [System.Windows.Forms.PowerLineStatus]::Online)
        }
    }

    function Test-LightTaskbar {
        try {
            $v = Get-ItemPropertyValue -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -Name 'SystemUsesLightTheme' -ErrorAction Stop
            return ($v -eq 1)
        } catch {
            return $false
        }
    }

    # The script keeps running in the message loop, so the console is only in the way.
    function Hide-ConsoleWindow {
        $handle = [PowerSelector.Native]::GetConsoleWindow()
        if ($handle -ne [System.IntPtr]::Zero) {
            $null = [PowerSelector.Native]::ShowWindow($handle, 0)   # 0 = SW_HIDE
        }
    }

    # PowerShell keeps a large working set that it will never touch again. Dropping it while
    # the menu is closed costs nothing; the pages fault back in when a menu opens. Only the
    # working set shrinks - the committed memory is the same.
    function Compress-IdleMemory {
        [System.GC]::Collect()
        [System.GC]::WaitForPendingFinalizers()
        [void][PowerSelector.Native]::EmptyWorkingSet([PowerSelector.Native]::GetCurrentProcess())
    }

    function New-BatteryIcon {
        param([int]$Percent, [bool]$Charging, [bool]$LightTaskbar)

        $bmp = New-Object System.Drawing.Bitmap 32, 32
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias

        if ($LightTaskbar) { $ink = [System.Drawing.Color]::FromArgb(255, 26, 26, 26) }
        else { $ink = [System.Drawing.Color]::White }

        $pen = New-Object System.Drawing.Pen($ink, 3)
        $brush = New-Object System.Drawing.SolidBrush($ink)
        try {
            $g.DrawRectangle($pen, 4, 8, 20, 16)    # body
            $g.FillRectangle($brush, 25, 13, 4, 6)  # terminal cap

            if ($Percent -ge 0) {
                $width = [int][Math]::Round(16 * ($Percent / 100.0))
                if ($width -lt 2) { $width = 2 }
                $color = $ink
                if ($Charging) { $color = [System.Drawing.Color]::FromArgb(255, 46, 204, 113) }
                elseif ($Percent -le 20) { $color = [System.Drawing.Color]::FromArgb(255, 231, 76, 60) }

                $fill = New-Object System.Drawing.SolidBrush($color)
                $g.FillRectangle($fill, 6, 10, $width, 12)
                $fill.Dispose()
            }
        } finally {
            $pen.Dispose()
            $brush.Dispose()
            $g.Dispose()
        }

        $handle = $bmp.GetHicon()
        $icon = ([System.Drawing.Icon]::FromHandle($handle)).Clone()
        [void][PowerSelector.Native]::DestroyIcon($handle)
        $bmp.Dispose()
        $icon
    }

    function Update-Tray {
        $battery = Get-BatteryState
        $plan = Get-ActivePlan

        $text = if ($battery.Present -and $battery.Percent -ge 0) { '{0}  -  {1}%' -f $plan.Name, $battery.Percent }
        else { $plan.Name }
        if ($text.Length -gt 63) { $text = $text.Substring(0, 63) }

        $state = '{0}|{1}|{2}|{3}' -f $plan.Name, $battery.Percent, $battery.Charging, $script:lightTaskbar
        if ($state -eq $script:lastState) { return }
        $script:lastState = $state

        $icon = New-BatteryIcon -Percent $battery.Percent -Charging $battery.Charging -LightTaskbar $script:lightTaskbar
        $old = $script:tray.Icon
        $script:tray.Icon = $icon
        if ($old) { $old.Dispose() }
        $script:tray.Text = $text
    }

    function Set-ActivePlan {
        param([string]$Guid)

        $null = powercfg.exe /setactive $Guid 2>&1
        if ($LASTEXITCODE -ne 0) {
            $script:tray.ShowBalloonTip(4000, 'Power plan not changed', "powercfg returned $LASTEXITCODE. Try running as administrator.", 'Warning')
        }
        $script:lastState = ''
        Update-Tray
    }

    function Show-PlanMenu {
        $menu = $script:menu

        # Toggle: a click while the menu is open closes it. The taskbar swallows that click,
        # so the open menu has to be closed here instead of waiting for a stray dismissal.
        if ($menu.Visible) {
            $script:menuClosedAt = Get-Date
            $menu.Close()
            return
        }

        # The dropdown does dismiss itself for clicks in some locations; do not reopen then.
        if (((Get-Date) - $script:menuClosedAt).TotalMilliseconds -lt $script:toggleWindowMs) { return }

        # Clear() leaves the old items to the GC. Dispose them, so managed memory and GDI
        # handles do not grow by one menu's worth on every open.
        $oldItems = @($menu.Items)
        $menu.Items.Clear()
        foreach ($item in $oldItems) { $item.Dispose() }

        $active = Get-ActivePlan

        foreach ($p in (Get-PowerPlans)) {
            $item = New-Object System.Windows.Forms.ToolStripMenuItem($p.Label)
            $item.Tag = $p.Guid
            if ($p.Guid -eq $active.Guid) {
                $item.Checked = $true
                $item.Font = $script:boldFont
            }
            $item.add_Click({
                    param($sender, $eventArgs)
                    Set-ActivePlan -Guid $sender.Tag
                })
            [void]$menu.Items.Add($item)
        }

        [void]$menu.Items.Add((New-Object System.Windows.Forms.ToolStripSeparator))

        $options = New-Object System.Windows.Forms.ToolStripMenuItem('Power options...')
        $options.add_Click({ Start-Process 'control.exe' 'powercfg.cpl' })
        [void]$menu.Items.Add($options)

        $quit = New-Object System.Windows.Forms.ToolStripMenuItem('Exit')
        $quit.add_Click({
                $script:tray.Visible = $false
                $script:context.ExitThread()
            })
        [void]$menu.Items.Add($quit)

        # The popup has no owner, so Windows would give it its own taskbar button. A tool
        # window style keeps it out of the taskbar and Alt+Tab, and survives Show().
        $null = $menu.Handle
        $exStyle = [PowerSelector.Native]::GetWindowLong($menu.Handle, -20)
        [void][PowerSelector.Native]::SetWindowLong($menu.Handle, -20, $exStyle -bor 0x80)

        $menu.Show([System.Windows.Forms.Cursor]::Position)
        $script:menuWatch.Start()
    }

    function Close-MenuIfClickedOutside {
        $menu = $script:menu
        if (-not $menu.Visible) { return }

        # Global key state: the popup never activates, so our thread never sees this click.
        $pressed = (([PowerSelector.Native]::GetAsyncKeyState(0x01) -band 0x8000) -ne 0) -or
        (([PowerSelector.Native]::GetAsyncKeyState(0x02) -band 0x8000) -ne 0)
        if (-not $pressed) { return }
        if ($menu.Bounds.Contains([System.Windows.Forms.Cursor]::Position)) { return }

        $script:menuClosedAt = Get-Date
        $menu.Close()
    }

    $script:context = New-Object System.Windows.Forms.ApplicationContext

    # One menu for the whole session. Disposing a menu from its Closed event races with Show
    # and throws "Cannot access a disposed object", so items are rebuilt in place instead.
    $script:menu = New-Object System.Windows.Forms.ContextMenuStrip
    $script:menu.ShowImageMargin = $false
    $script:menu.ShowCheckMargin = $true

    # One bold font for the active plan, reused instead of allocating a Font per menu open.
    $script:boldFont = New-Object System.Drawing.Font($script:menu.Font, [System.Drawing.FontStyle]::Bold)

    $script:tray = New-Object System.Windows.Forms.NotifyIcon
    $script:lightTaskbar = Test-LightTaskbar

    # One-shot timer: shows the menu just after the tray click has been handled.
    $script:showTimer = New-Object System.Windows.Forms.Timer
    $script:showTimer.Interval = 80

    # Closing the menu with a click on the icon must not immediately reopen it.
    $script:toggleWindowMs = 400
    $script:menu.add_Closed({
            $script:menuClosedAt = Get-Date
            $script:menuWatch.Stop()
            # Trim after the close completes, not inside the event: collection + trimming takes
            # long enough to delay Close() and make a quick second click toggle the wrong way.
            $script:trimTimer.Stop()
            $script:trimTimer.Start()
        })

    # Watches for clicks outside the open menu. Needed because the popup never activates,
    # so Windows has no reason to dismiss it when another window is clicked.
    $script:menuWatch = New-Object System.Windows.Forms.Timer
    $script:menuWatch.Interval = 30
    $script:menuWatch.add_Tick({ Close-MenuIfClickedOutside })

    Hide-ConsoleWindow

    $script:tray.add_MouseUp({
            param($sender, $eventArgs)
            if ($eventArgs.Button -ne [System.Windows.Forms.MouseButtons]::Left -and
                $eventArgs.Button -ne [System.Windows.Forms.MouseButtons]::Right) { return }

            # Show after the click finishes. Opening a menu inside the click itself lets the
            # pending mouse message dismiss it, or worse, dispose it while Show is running.
            $script:showTimer.Stop()
            $script:showTimer.Start()
        })

    $script:showTimer.add_Tick({
            $script:showTimer.Stop()
            Show-PlanMenu
        })

    Update-Tray
    $script:tray.Visible = $true

    # Battery charge changes while idle, so refresh the icon and tooltip.
    $script:timer = New-Object System.Windows.Forms.Timer
    $script:timer.Interval = 30000
    $script:timer.add_Tick({
            Update-Tray
            # The refresh (a powercfg process) faults pages back in, so trim again afterwards.
            $script:trimTimer.Stop()
            $script:trimTimer.Start()
        })
    $script:timer.Start()

    # Give the startup work (Add-Type, first icon, first tooltip) time to become garbage, then
    # hand the pages back. The same one-shot timer re-runs half a second after every menu close.
    $script:trimTimer = New-Object System.Windows.Forms.Timer
    $script:trimTimer.Interval = 500
    $script:trimTimer.add_Tick({
            $script:trimTimer.Stop()
            # Not while the menu is up: the trim would only have to fault those pages back in.
            if ($script:menu.Visible) { return }
            Compress-IdleMemory
        })
    $script:trimTimer.Start()

    [System.Windows.Forms.Application]::Run($script:context)
} finally {
    if ($script:trimTimer) { $script:trimTimer.Dispose() }
    if ($script:boldFont) { $script:boldFont.Dispose() }
    if ($script:menuWatch) { $script:menuWatch.Dispose() }
    if ($script:showTimer) { $script:showTimer.Dispose() }
    if ($script:timer) { $script:timer.Dispose() }
    if ($script:menu) { $script:menu.Dispose() }
    if ($script:tray) { $script:tray.Dispose() }
    $mutex.ReleaseMutex()
    $mutex.Dispose()
}
