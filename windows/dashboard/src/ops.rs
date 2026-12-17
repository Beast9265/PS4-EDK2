//! What the dashboard does with administrator rights: one PowerShell script per operation, run elevated
//! (Windows asks first).  The script is written to the user's own folder, so the elevated side starts from a
//! short command that carries the script's SHA-256: it reads the file once, checks that hash and runs what it
//! read, so the script cannot be swapped between the question and the run.  The script in turn copies the
//! package to %ProgramData%\42EDK2 (writable by SYSTEM and Administrators only) and checks the package's
//! hashes there before running anything from it.
//!
//! The results come back in %ProgramData%\42EDK2\last-run.txt: "START <nonce>", one "RESULT <name> <ok|fail|
//! reboot|nodevice>" per step, "RESTART" when a restart is needed, then "DONE" or "ERROR <message>".

use crate::pkg::{Content, Package};
use sha2::{Digest, Sha256};

pub enum Action {
    /// Run each driver's install.ps1
    Install(Vec<&'static str>),
    /// cks\Install-Ps4SiPolicy.ps1: SiPolicy.p7b onto the EFI system partition
    Policy,
    /// ps4cks\Enable-Ps4Cks.ps1: custom kernel signers on Windows 10 (unofficial), over two restarts
    Cks10,
    /// ps4cks\Enable-Ps4Cks.ps1 -KeeperOnly: (re)installs ps4cks without touching CKS
    Keeper,
    /// bcdedit /set testsigning on (needs Secure Boot off)
    TestSigning,
}

/// A single-quoted PowerShell string.
fn q(s: &str) -> String {
    format!("'{}'", s.replace('\'', "''"))
}

pub fn script(pkg: Option<&Package>, action: &Action, nonce: &str) -> String {
    let mut s = String::new();
    s.push_str("$ErrorActionPreference = 'Stop'\n");
    s.push_str(&format!("$Nonce = {}\n", q(nonce)));
    match pkg {
        Some(p) => {
            s.push_str(&format!("$Source = {}\n", q(&p.path.to_string_lossy())));
            s.push_str(&format!("$Root = {}\n", q(p.root.trim_end_matches('\\'))));
            match &p.content {
                Content::Zip { sha256 } => {
                    s.push_str("$Kind = 'zip'\n");
                    s.push_str(&format!("$ZipSha = {}\n$Files = @()\n", q(sha256)));
                }
                Content::Folder { files } => {
                    s.push_str("$Kind = 'folder'\n$ZipSha = ''\n$Files = @(\n");
                    for (rel, h) in files {
                        s.push_str(&format!("    ,@({}, {})\n", q(rel), q(h)));
                    }
                    s.push_str(")\n");
                }
            }
        }
        None => s.push_str("$Kind = 'none'\n$Source = ''\n$Root = ''\n$ZipSha = ''\n$Files = @()\n"),
    }
    let (name, drivers) = match action {
        Action::Install(d) => ("install", d.iter().map(|d| q(d)).collect::<Vec<_>>().join(", ")),
        Action::Policy => ("policy", String::new()),
        Action::Cks10 => ("cks10", String::new()),
        Action::Keeper => ("keeper", String::new()),
        Action::TestSigning => ("testsign", String::new()),
    };
    s.push_str(&format!("$Action = '{name}'\n$Drivers = @({drivers})\n"));
    s.push_str(BODY);
    s
}

const BODY: &str = r#"
$Home42 = Join-Path $env:ProgramData '42EDK2'
$Results = Join-Path $Home42 'last-run.txt'
$PS = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
New-Item $Home42 -ItemType Directory -Force | Out-Null
# SYSTEM and Administrators change it; users read the results and logs
& icacls.exe $Home42 /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
# without its own permissions the folder is no safe place to run from: nothing runs (no START line)
if ($LASTEXITCODE -ne 0) { return }
function Write-Result([string] $line) { Add-Content -LiteralPath $Results -Value $line -Encoding UTF8 }
# the dashboard shows "Restart" as the next step while this is newer than the start of Windows
function Need-Restart {
    Write-Result 'RESTART'
    Set-Content -LiteralPath (Join-Path $Home42 'restart-pending') -Value ([DateTimeOffset]::UtcNow.ToUnixTimeSeconds()) -Encoding ASCII
}
Set-Content -LiteralPath $Results -Value "START $Nonce" -Encoding UTF8

# unpacked in Windows' own temp folder (only SYSTEM and Administrators write there) and removed afterwards
$work = Join-Path $env:SystemRoot ('Temp\42EDK2-' + [guid]::NewGuid().ToString('N'))
try {
    if ($Kind -eq 'zip') {
        $z = "$work.zip"
        Copy-Item -LiteralPath $Source -Destination $z
        if ((Get-FileHash -LiteralPath $z -Algorithm SHA256).Hash -ne $ZipSha) {
            Remove-Item -LiteralPath $z -Force
            throw 'The package changed after it was chosen: choose it again.'
        }
        Expand-Archive -LiteralPath $z -DestinationPath $work
        Remove-Item -LiteralPath $z -Force
    } elseif ($Kind -eq 'folder') {
        Copy-Item -LiteralPath $Source -Destination $work -Recurse -Force
        $have = @(Get-ChildItem -LiteralPath $work -Recurse -File -Force)
        if ($have.Count -ne $Files.Count) { throw 'The package folder changed after it was chosen: choose it again.' }
        foreach ($f in $Files) {
            $p = Join-Path $work $f[0]
            if (-not (Test-Path -LiteralPath $p -PathType Leaf) -or (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash -ne $f[1]) {
                throw "The package folder changed after it was chosen ($($f[0])): choose it again."
            }
        }
    }
    $pkg = if ($Root) { Join-Path $work $Root } else { $work }

    function Run-Script([string] $name, [string] $path, [string[]] $more) {
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { Write-Result "RESULT $name fail not in this package"; return -1 }
        # Windows PowerShell 5.1 turns a native command's redirected stderr into errors: with Stop, its first
        # line would end this script.  The exit code decides instead.
        $ErrorActionPreference = 'Continue'
        & $PS -NoProfile -ExecutionPolicy Bypass -File $path @more *>&1 | Out-File -LiteralPath (Join-Path $Home42 "$name.log") -Encoding UTF8
        return $LASTEXITCODE
    }

    switch ($Action) {
        'install' {
            foreach ($d in $Drivers) {
                $dir = Join-Path $pkg $d
                [void](Run-Script $d (Join-Path $dir 'install.ps1') @())
                $log = Join-Path $dir 'install.log'
                if (-not (Test-Path -LiteralPath $log)) { Write-Result "RESULT $d fail no install.log"; continue }
                Copy-Item -LiteralPath $log -Destination (Join-Path $Home42 "$d-install.log") -Force
                $text = Get-Content -LiteralPath $log -Raw
                $m = [regex]::Match($text, 'pnputil exit code (-?\d+)')
                if ($text -match 'FAILED') {
                    $why = ([regex]::Match($text, 'FAILED: ([^\r\n]*)')).Groups[1].Value
                    Write-Result "RESULT $d fail $why"
                } elseif (-not $m.Success) {
                    Write-Result "RESULT $d fail pnputil did not run"
                } else {
                    switch ([int]$m.Groups[1].Value) {
                        0 { Write-Result "RESULT $d ok" }
                        3010 { Write-Result "RESULT $d reboot"; Need-Restart }
                        259 { Write-Result "RESULT $d nodevice" }
                        default { Write-Result "RESULT $d fail pnputil exit code $($m.Groups[1].Value)" }
                    }
                }
            }
        }
        'policy' {
            # 0 installed (restart), 10 the same policy was already there (nothing changed)
            $c = Run-Script 'policy' (Join-Path $pkg 'cks\Install-Ps4SiPolicy.ps1') @()
            if ($c -eq 0 -or $c -eq 10) {
                Set-Content -LiteralPath (Join-Path $Home42 'policy-installed') -Value 'yes' -Encoding ASCII
                if ($c -eq 0) { Write-Result 'RESULT policy ok'; Need-Restart } else { Write-Result 'RESULT policy ok already installed' }
            } else { Write-Result 'RESULT policy fail see policy.log' }
        }
        'cks10' {
            if ((Run-Script 'cks10' (Join-Path $pkg 'ps4cks\Enable-Ps4Cks.ps1') @('-NoPrompt')) -eq 0) { Write-Result 'RESULT cks10 ok'; Need-Restart }
            else { Write-Result 'RESULT cks10 fail see cks10.log' }
        }
        'keeper' {
            if ((Run-Script 'keeper' (Join-Path $pkg 'ps4cks\Enable-Ps4Cks.ps1') @('-NoPrompt', '-KeeperOnly')) -eq 0) { Write-Result 'RESULT keeper ok'; Need-Restart }
            else { Write-Result 'RESULT keeper fail see keeper.log' }
        }
        'testsign' {
            $ErrorActionPreference = 'Continue'
            & bcdedit.exe /set testsigning on *>&1 | Out-File -LiteralPath (Join-Path $Home42 'testsign.log') -Encoding UTF8
            if ($LASTEXITCODE -eq 0) { Write-Result 'RESULT testsign ok'; Need-Restart }
            else { Write-Result 'RESULT testsign fail Secure Boot is on (turn it off in UEFI Setup), see testsign.log' }
        }
    }
    Write-Result 'DONE'
} catch {
    Write-Result ('ERROR ' + $_.Exception.Message)
} finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue }
}
"#;

/// The elevated command line: checks the script file against `sha256` and runs it.
pub fn bootstrap(script_path: &str, sha256: &str) -> String {
    let cmd = format!(
        "$b=[IO.File]::ReadAllBytes({});$h=([BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($b))) -replace '-','';\
         if($h -ne '{sha256}'){{exit 87}};& ([ScriptBlock]::Create([Text.Encoding]::UTF8.GetString($b)))",
        q(script_path)
    );
    let utf16: Vec<u8> = cmd.encode_utf16().flat_map(u16::to_le_bytes).collect();
    format!("-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -EncodedCommand {}", base64(&utf16))
}

pub fn sha256_hex(b: &[u8]) -> String {
    Sha256::digest(b).iter().map(|x| format!("{x:02X}")).collect()
}

fn base64(b: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut o = String::with_capacity(b.len().div_ceil(3) * 4);
    for c in b.chunks(3) {
        let n = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        for i in 0..4 {
            if i <= c.len() {
                o.push(T[(n >> (18 - 6 * i) & 63) as usize] as char);
            } else {
                o.push('=');
            }
        }
    }
    o
}

#[derive(Clone, Debug, Default)]
pub struct Outcome {
    /// (name, ok|fail|reboot|nodevice, detail)
    pub steps: Vec<(String, String, String)>,
    pub restart: bool,
    pub done: bool,
    pub error: Option<String>,
}

/// Reads last-run.txt; None when it is not from this run (`nonce`).
pub fn outcome(text: &str, nonce: &str) -> Option<Outcome> {
    let mut lines = text.trim_start_matches('\u{feff}').lines();
    if lines.next()?.trim() != format!("START {nonce}") {
        return None;
    }
    let mut o = Outcome::default();
    for l in lines {
        let l = l.trim_start_matches('\u{feff}').trim();
        if let Some(r) = l.strip_prefix("RESULT ") {
            let mut it = r.splitn(3, ' ');
            let (name, st, detail) = (it.next().unwrap_or(""), it.next().unwrap_or(""), it.next().unwrap_or(""));
            o.steps.push((name.into(), st.into(), detail.into()));
        } else if l == "RESTART" {
            o.restart = true;
        } else if l == "DONE" {
            o.done = true;
        } else if let Some(e) = l.strip_prefix("ERROR ") {
            o.error = Some(e.into());
        }
    }
    Some(o)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn b64() {
        assert_eq!(base64(b"Man"), "TWFu");
        assert_eq!(base64(b"Ma"), "TWE=");
        assert_eq!(base64(b"M"), "TQ==");
    }

    #[test]
    fn parse() {
        let t = "\u{feff}START x1\r\nRESULT ps4gbe ok\r\nRESULT ps4gpu fail nothing to install on\r\nRESTART\r\nDONE\r\n";
        let o = outcome(t, "x1").unwrap();
        assert_eq!(o.steps.len(), 2);
        assert_eq!(o.steps[1].2, "nothing to install on");
        assert!(o.restart && o.done);
        assert!(outcome(t, "other").is_none());
    }

    #[test]
    fn quoting() {
        assert_eq!(q("it's"), "'it''s'");
    }
}
