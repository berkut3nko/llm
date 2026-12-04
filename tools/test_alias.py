"""Display alias of the repo root in TUI output (harness/paths.py alias_paths, repo_alias).

  python -I tools/test_alias.py
"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "harness"))
import paths as P  # noqa: E402

WSL = r"\\wsl.localhost\archlinux\home\oleks\rc_video_server_cluster\.worktrees\bars4"
WIN = r"C:\Users\oleks\Projects\llm"
cases = [
    (WSL, r"Read(\\wsl.localhost\archlinux\home\oleks\rc_video_server_cluster\.worktrees\bars4\docs\TASKS.md)",
     r"Read(bars4\docs\TASKS.md)"),
    (WSL, "git -C \"//wsl.localhost/archlinux/home/oleks/rc_video_server_cluster/.worktrees/bars4\" log",
     "git -C \"bars4\" log"),
    (WSL, r"\\wsl$\archlinux\home\oleks\rc_video_server_cluster\.worktrees\bars4\src\a.cs", r"bars4\src\a.cs"),
    (WSL, "wsl -e bash /home/oleks/rc_video_server_cluster/.worktrees/bars4/tools/wsl/build.sh",
     "wsl -e bash bars4/tools/wsl/build.sh"),
    (WSL, "Bars.Core -> /home/oleks/rc_video_server_cluster/.worktrees/bars4/src/x.dll (two: "
          "/home/oleks/rc_video_server_cluster/.worktrees/bars4)",
     "Bars.Core -> bars4/src/x.dll (two: bars4)"),
    (WSL, "bash: C:/Program Files/Git/home/oleks/rc_video_server_cluster/.worktrees/bars4/build.sh",
     "bash: C:/Program Files/Git/home/oleks/rc_video_server_cluster/.worktrees/bars4/build.sh"),
    (WSL, "/home/oleks/rc_video_server_cluster/.worktrees/bars4x/a", "/home/oleks/rc_video_server_cluster/.worktrees/bars4x/a"),
    (WSL, "/home/oleks/rc_video_server_cluster/.worktrees/bars4.bak/a", "/home/oleks/rc_video_server_cluster/.worktrees/bars4.bak/a"),
    (WSL, "nothing to see here", "nothing to see here"),
    (WSL, "Workspace is /home/oleks/rc_video_server_cluster/.worktrees/bars4.", "Workspace is bars4."),
    (WIN, r"Edit(C:\Users\oleks\Projects\llm\harness\agent.py)", r"Edit(llm\harness\agent.py)"),
    (WIN, "python -I c:/users/oleks/projects/llm/tools/x.py", "python -I llm/tools/x.py"),
    (WIN, "cd /c/Users/oleks/Projects/llm && ls /mnt/c/Users/oleks/Projects/llm/docs", "cd llm && ls llm/docs"),
    (WIN, r"C:\Users\oleks\Projects\llm2\x", r"C:\Users\oleks\Projects\llm2\x"),
]
fails = 0
for repo, text, want in cases:
    got = P.alias_paths(text, repo)
    ok = got == want
    fails += not ok
    print(f"{'ok ' if ok else 'BAD'} {got}" + ("" if ok else f"\n    want {want}"))
for repo, want in ((WSL, "bars4"), (WIN, "llm"), ("wsl:~/rc_video_server_cluster/.worktrees/bars4/", "bars4")):
    got = P.repo_alias(repo)
    fails += got != want
    print(f"{'ok ' if got == want else 'BAD'} repo_alias {repo} -> {got}")
print("FAILURES:", fails)
sys.exit(1 if fails else 0)
