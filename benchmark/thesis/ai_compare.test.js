"use strict";
const {test} = require("node:test");
const assert = require("node:assert/strict");
const {spawnSync} = require("node:child_process");
const path = require("node:path");
const {parse, compare, snapshot, sanitize, validateAlert, createQuery} = require("./ai_compare.js");

const key = "sk-testdiagnosis987654321";
const alertRecord = {server_name: "bench-private", incident_id: "42", metric: "cpu_percent",
  threshold: 80, observed: 93, operator: "gt", timestamp_utc: "2026-12-12T15:00:00Z"};
const alert = validateAlert(alertRecord, "bench-private", "42");

test("CLI defaults to deny billing and transmission and only accepts loopback Manager", () => {
  const args = ["--alert","a.json","--host","bench-private","--incident-id","42","--out","b.json"];
  assert.equal(parse(args).allowApi, false);
  assert.equal(parse([...args,"--allow-api"]).allowApi, true);
  assert.throws(() => parse([...args, "--manager","10.0.0.1:50051"]), /回环/);
  const child = spawnSync(process.execPath, [path.join(__dirname,"ai_compare.js"), ...args], {encoding:"utf8"});
  assert.equal(child.status, 1);
  assert.match(child.stderr, /Refusing model calls without --allow-api/);
});

test("baseline accepts only real matching alarm-shaped data, rejects unmatched or untriggered samples", () => {
  assert.equal(alert.host, "lab-worker");
  assert.equal(Object.hasOwn(alert,"incident_id"), false);
  assert.equal(Object.hasOwn(alert,"timestamp_utc"), false);
  assert.throws(() => validateAlert({...alertRecord, observed: 77}, "bench-private", "42"), /did not trigger/);
  assert.throws(() => validateAlert({...alertRecord, evidence: []}, "bench-private", "42"), /Invalid alert/);
  assert.throws(() => validateAlert(alertRecord, "different-host", "42"), /Invalid alert/);
});

test("tool requires matching closed incident and numeric kernel probe evidence; strips private fields", () => {
  const incident = {id: "42", server_name: "bench-private", active: false,
    start_time_ms: "10", end_time_ms: "20", state: "DIAGNOSTIC",
    evidence: [{id:"original-private-id",source:"DiagnosticSnapshot.scheduler", type:"scheduler_switches",
      target:"10.0.0.1", value: 123, timestamp_ms:"20", detail:key, unit: "events"}]};
  const data = snapshot(incident, "bench-private", "42");
  assert.deepEqual(data.evidence, [{id:"evidence-1",source:"DiagnosticSnapshot.scheduler",
    type:"scheduler_switches",value:123,elapsed_from_incident_start_ms:10,unit:"events"}]);
  assert.throws(() => snapshot({...incident, active:true}, "bench-private", "42"), /close/);
  assert.throws(() => snapshot({...incident,evidence:[{...incident.evidence[0],
    type:"diagnostic_capability_degraded"}]}, "bench-private", "42"), /No timestamped/);
  assert.throws(() => snapshot(incident, "different-host", "42"), /different host/);
});

test("mock model completes paired control and treatment, only treatment sees read-only RPC evidence", async () => {
  const report = {arms:{}};
  const outbound = [];
  let reads = 0;
  const outputs = [
    {content:"baseline diagnosis\n"},
    {content:null, tool_calls:[{id:"x",type:"function",function:{name:"get_incident_detail",arguments:"{}"}}]},
    {content:"treatment diagnosis\n"}
  ];
  const ok = await compare({alert, model:"deepseek-flash", secret:key, report,
    getEvidence:async () => { reads++; return {evidence:[{type:"oncpu_stack",value:17}]}; },
    fetcher:async (url,opts) => {
      assert.equal(opts.headers.Authorization, "Bearer "+key);
      assert.match(url, /^https:\/\/api\.deepseek\.com\//);
      outbound.push(JSON.parse(opts.body));
      return {ok:true,status:200,json:async () => ({choices:[{message:outputs.shift()}]})};
    }
  });
  assert.equal(ok,true);
  assert.equal(reads,1);
  const [control, treatment, answer] = outbound;
  assert.deepEqual(control.messages,treatment.messages);
  assert.equal(control.temperature,treatment.temperature);
  assert.equal(control.max_tokens,treatment.max_tokens);
  assert.equal(Object.hasOwn(control,"tools"),false);
  assert.equal(treatment.tool_choice,"required");
  assert.match(answer.messages.at(-1).content,/oncpu_stack/);
  assert.equal(answer.tool_choice,"none");
  assert.equal(report.arms.threshold_only.original_answer,"baseline diagnosis\n");
  assert.equal(report.arms.threshold_plus_tool.original_answer,"treatment diagnosis\n");
  assert.equal(report.arms.threshold_only.model_request_rounds,1);
  assert.equal(report.arms.threshold_plus_tool.model_request_rounds,2);
  assert.equal(report.arms.threshold_plus_tool.tool_call_count,1);
  assert.ok(!JSON.stringify(sanitize({secret:key, text:"Bearer "+key},key)).includes(key));
});

test("malformed tool selection never executes a read", async () => {
  const report = {arms:{}};
  const responses = [{content:"baseline"},{tool_calls:[{id:"y",
    function:{name:"get_incident_detail",arguments:'{"incident_id":"43"}'}}]}];
  let requested = 0;
  const ok = await compare({alert, model:"deepseek-flash", secret:key, report,
    getEvidence:async () => {requested++;},
    fetcher:async () => ({ok:true,status:200,json:async () => ({choices:[{message:responses.shift()}]})})});
  assert.equal(ok,false);
  assert.equal(requested,0);
  assert.equal(report.arms.threshold_plus_tool.status,"failed");
});

test("mock QueryService exercises the real gRPC client with the pinned numeric ID", async t => {
  const requireWeb = require("node:module").createRequire(path.resolve(__dirname,
    "../../web_dashboard_example/package.json"));
  const grpc = requireWeb("@grpc/grpc-js");
  const loader = requireWeb("@grpc/proto-loader");
  const definition = loader.loadSync(path.resolve(__dirname, "../../proto/query_api.proto"), {
    keepCase: true, longs: String, defaults: false
  });
  const server = new grpc.Server();
  server.addService(grpc.loadPackageDefinition(definition).monitor.proto.QueryService.service, {
    GetIncidentDetail: (call, cb) => cb(null, {incident: {
      id: call.request.incident_id, server_name: "bench-private"
    }})
  });
  t.after(() => server.forceShutdown());
  const port = await new Promise((resolve,reject) => server.bindAsync("127.0.0.1:0",
    grpc.ServerCredentials.createInsecure(), (err, p) => err ? reject(err) : resolve(p)));
  const query = createQuery("127.0.0.1:" + port);
  t.after(() => query.close());
  assert.deepEqual((({id,server_name}) => ({id,server_name}))(await query.get("42")),
    {id:"42",server_name:"bench-private"});
});
