'use strict';
// Local-only integration client: preserves gRPC status and source metadata.
const path = require('node:path');
const readline = require('node:readline');
const fromWeb = require('node:module').createRequire(path.resolve('web_dashboard_example/package.json'));
const grpc = fromWeb('@grpc/grpc-js');
const loader = fromWeb('@grpc/proto-loader');
const proto = grpc.loadPackageDefinition(loader.loadSync('proto/query_api.proto', {
  keepCase: true, longs: String, enums: String, defaults: true, oneofs: true,
})).monitor.proto;
const client = new proto.QueryService('127.0.0.1:50051', grpc.credentials.createInsecure());
const commands = new Set(['GetIncidents', 'GetIncidentDetail', 'GetActiveDiagnosis']);
const project = (i) => ({
  id: String(i.id), severity: i.severity, state: i.state, active: i.active,
  start_time_ms: String(i.start_time_ms), end_time_ms: String(i.end_time_ms),
  evidence_count: i.evidence?.length || 0,
  root_causes: (i.root_causes || []).map((x) => x.type || x.root_cause || ''),
});
(async () => {
  for await (const line of readline.createInterface({ input: process.stdin })) {
    const { name, payload } = JSON.parse(line);
    if (!commands.has(name)) throw new Error('unexpected RPC');
    const result = await new Promise((resolve) => {
      let source = '';
      const call = client[name](payload, { deadline: Date.now() + 3500 }, (err, value) => {
        resolve(err ? { code: err.code, details: err.details, source } : {
          code: grpc.status.OK, source, total_count: value.total_count,
          incidents: value.incidents?.map(project), incident: value.incident && project(value.incident),
        });
      });
      call.on('metadata', (md) => { source = String(md.get('kernscope-incident-source')[0] || ''); });
    });
    process.stdout.write(JSON.stringify(result) + '\n');
  }
  client.close();
})().catch((err) => { console.error(err.message); process.exit(1); });
