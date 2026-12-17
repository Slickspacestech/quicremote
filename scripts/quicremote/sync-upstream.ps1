<#
.SYNOPSIS
  Bring upstream TailRemote into QuicRemote without rename noise.

.DESCRIPTION
  Two long-lived branches:
    upstream-rebranded  = rebrand.py applied to upstream/main, plus scripts/quicremote/.
                          Nothing else is ever committed here by hand.
    main                = upstream-rebranded + our work.

  This script makes a new upstream-rebranded commit whose tree is exactly
  rebrand(upstream/main) + our tooling, with two parents (the previous
  upstream-rebranded and upstream/main), then merges it into main. Conflicts
  in that last merge are real ones: places where we and upstream both changed
  the same code. Resolve them by hand.

  Never send anything upstream: TailRemote closes every external pull request.

.PARAMETER Ref
  The upstream ref to take (default upstream/main). Pin a commit to take less.

.PARAMETER NoMerge
  Only update upstream-rebranded; leave main alone.
#>
[CmdletBinding()]
param(
    [string]$Ref = 'upstream/main',
    [switch]$NoMerge
)
$ErrorActionPreference = 'Stop'
function Assert-Exit($what) { if ($LASTEXITCODE -ne 0) { throw "$what failed (exit $LASTEXITCODE)" } }

$root = (git rev-parse --show-toplevel); Assert-Exit 'git rev-parse'
Set-Location $root
if (git status --porcelain) { throw 'Working tree is not clean. Commit or stash first.' }

git fetch upstream --tags; Assert-Exit 'git fetch upstream'
$upstream = (git rev-parse "$Ref^{commit}"); Assert-Exit "resolve $Ref"
$prev = (git rev-parse 'upstream-rebranded^{commit}'); Assert-Exit 'resolve upstream-rebranded'
$startBranch = (git rev-parse --abbrev-ref HEAD)

git merge-base --is-ancestor $upstream $prev
if ($LASTEXITCODE -eq 0) {
    Write-Host "upstream-rebranded already contains $upstream."
} else {
    # Rebrand in a worktree of its own: in this checkout, upstream's .gitignore would let
    # `git add -A` sweep up whatever main ignores (qr/.deps, build output) into the commit.
    $work = Join-Path ([System.IO.Path]::GetTempPath()) ("qr-rebrand-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
    git worktree add --quiet --detach $work $upstream; Assert-Exit 'worktree add'
    try {
        Push-Location $work
        # Always main's tooling, so a fix to rebrand.py on main applies to the next sync.
        git checkout main -- scripts/quicremote; Assert-Exit 'restore tooling'
        python scripts/quicremote/rebrand.py $work; Assert-Exit 'rebrand.py'
        git add -A; Assert-Exit 'git add'
        $tree = (git write-tree); Assert-Exit 'write-tree'
        $short = $upstream.Substring(0, 10)
        $commit = (git commit-tree $tree -p $prev -p $upstream -m "Merge upstream $short, rebranded`n`nTree = scripts/quicremote/rebrand.py applied to $Ref ($upstream)."); Assert-Exit 'commit-tree'
        git branch -f upstream-rebranded $commit; Assert-Exit 'move upstream-rebranded'
        Write-Host "upstream-rebranded -> $commit (upstream $short)"
    } finally {
        Pop-Location
        git worktree remove --force $work
        git checkout --quiet $startBranch
    }
}

if (-not $NoMerge) {
    git checkout --quiet main; Assert-Exit 'checkout main'
    git config merge.ours.driver true   # .gitattributes: README.md / SKILL.md stay ours
    git merge --no-ff upstream-rebranded -m "Merge upstream-rebranded ($($upstream.Substring(0, 10)))"
    if ($LASTEXITCODE -ne 0) {
        Write-Warning 'Merge stopped on conflicts. Resolve them, run the tests, then git commit.'
        Write-Warning 'Files main deleted on purpose (upstream workflows, templates, FUNDING.yml): keep them deleted with git rm.'
        exit 1
    }
    python scripts/quicremote/rebrand.py --check $root
    if ($LASTEXITCODE -ne 0) { Write-Warning 'Some files on main still carry the old brand (listed above).' }
}
