#!/usr/bin/env bash
# Secrets belong only in this process, after staging with the secret absent.
set -Eeuo pipefail
umask 077
stage="$RUNNER_TEMP/kernscope-ai-stage"
out="$RUNNER_TEMP/kernscope-thesis/fault-cpu/ai-candidates"
test -f "$stage/ready"
trap 'touch "$stage/done"' EXIT
test -n "${DEEPSEEK_API_KEY:-}" || { echo "DeepSeek secret is not configured."; exit 2; }
# Select one closed incident containing a genuine in-window CPU alert and
# eligible probe evidence; never model-call from candidate JSON alone.
node - "$out" "$stage" <<'NODE' >"$stage/selection.log" 2>&1
const fs=require("node:fs"), path=require("node:path");
const impl=require("./benchmark/thesis/ai_compare");
const [cwd,stage]=process.argv.slice(2);
const q=impl.createQuery("127.0.0.1:50051");
async function run(){
  const files=fs.readdirSync(cwd).filter(f=>/^threshold-\d{1,20}\.json$/.test(f)).sort();
  for (const f of files) {
    const alertFile=path.join(cwd,f);
    const raw=JSON.parse(fs.readFileSync(alertFile,"utf8"));
    const id=f.match(/\d{1,20}/)[0], host=raw.server_name;
    try {
      impl.validateAlert(raw,host,id);
      const incident=await q.get(id);
      impl.snapshot(incident,host,id);
      const when=Date.parse(raw.timestamp_utc);
      if (when<Number(incident.start_time_ms)||when>Number(incident.end_time_ms)) continue;
      fs.writeFileSync(path.join(stage,"selected.json"),JSON.stringify({id,host,alertFile}),{flag:"wx",mode:0o600});
      return;
    } catch (_) { /* no eligible closed, timestamped pair for this candidate */ }
  }
  throw new Error("No closed real CPU fault with qualifying probe evidence and a matched threshold crossing.");
}
run().catch(()=>{process.exitCode=4;}).finally(()=>q.close());
NODE
# Never show the chosen host, event id, input or output on the public console.
node - "$stage" <<'NODE' >"$stage/comparison.log" 2>&1
const {spawnSync}=require("node:child_process"),fs=require("node:fs"),path=require("node:path");
const stage=process.argv[2];
const {id,host,alertFile}=JSON.parse(fs.readFileSync(path.join(stage,"selected.json"),"utf8"));
const r=spawnSync(process.execPath,["benchmark/thesis/ai_compare.js","--allow-api",
  "--alert",alertFile,"--host",host,"--incident-id",id,"--out",path.join(stage,"deepseek-ab.json")],
  {stdio:"inherit",timeout:110000});
process.exitCode=r.status??2;
NODE
