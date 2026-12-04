# Sweep Vulkan env switches / batch sizes with llama-bench (pp512 + tg128, 2 reps each).
# Results appended to logs\vk_sweep.jsonl. Run from repo root: powershell -File tools\vk_sweep.ps1
$root  = Split-Path $PSScriptRoot -Parent
$bench = Join-Path $root "bin\vulkan\llama-bench.exe"
$model = Join-Path $root "models\qwen3.8-flash-next\IQ3_XXS\Qwen3.8-Flash-Next-GSQ-RCO-IQ3_XXS-00001-of-00002.gguf"
$out   = Join-Path $root "logs\vk_sweep.jsonl"
$common = @("-m", $model, "-lm", "mmap", "-lzm", "on", "-ngl", "99", "-fa", "on", "-t", "4",
            "-p", "512", "-n", "128", "-r", "2", "-o", "jsonl")

$variants = [ordered]@{
    "default"          = @{}
    "force_mmvq"       = @{ GGML_VK_FORCE_MMVQ = "1" }
    "disable_mmvq"     = @{ GGML_VK_DISABLE_MMVQ = "1" }
    "prefer_host_mem"  = @{ GGML_VK_PREFER_HOST_MEMORY = "1" }
    "no_hostvis_vidmem"= @{ GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM = "1" }
    "disable_fusion"   = @{ GGML_VK_DISABLE_FUSION = "1" }
    "nodes_per_submit_200" = @{ GGML_VK_MAX_NODES_PER_SUBMIT = "200" }
}
$extra = [ordered]@{ "ub1024" = @("-ub", "1024", "-b", "2048"); "ub2048" = @("-ub", "2048", "-b", "2048") }

function Run-One($name, $envs, $args2) {
    foreach ($k in $envs.Keys) { Set-Item "env:$k" $envs[$k] }
    $t0 = Get-Date
    $lines = & $bench @common @args2 2>$null
    foreach ($k in $envs.Keys) { Remove-Item "env:$k" -ErrorAction SilentlyContinue }
    foreach ($l in $lines) {
        if ($l -match '^\{') {
            $o = $l | ConvertFrom-Json
            $rec = [ordered]@{ variant = $name; n_prompt = $o.n_prompt; n_gen = $o.n_gen;
                               avg_ts = [math]::Round($o.avg_ts, 2); stddev_ts = [math]::Round($o.stddev_ts, 2) }
            ($rec | ConvertTo-Json -Compress) | Add-Content -Encoding utf8 $out
            ($rec | ConvertTo-Json -Compress)
        }
    }
    "# $name took {0:N0}s" -f ((Get-Date) - $t0).TotalSeconds
}

foreach ($n in $variants.Keys) { Run-One $n $variants[$n] @() }
foreach ($n in $extra.Keys)    { Run-One $n @{} $extra[$n] }
