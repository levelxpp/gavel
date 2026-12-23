#include "gavel/service.h"

namespace gavel {

// A single self-contained page: pick a problem, paste code, watch the verdict arrive.
// All server data is inserted with textContent, never innerHTML.
std::string webUiHtml() {
    return R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Gavel - online judge</title>
<style>
  :root { --bg:#0f172a; --panel:#111c33; --line:#22304d; --text:#e2e8f0; --muted:#94a3b8; --accent:#f59e0b;
          --ok:#22c55e; --bad:#ef4444; --warn:#eab308; }
  * { box-sizing: border-box; }
  body { margin:0; font:15px/1.5 Inter, "Segoe UI", Helvetica, Arial, sans-serif; background:var(--bg); color:var(--text); }
  header { padding:18px 28px; border-bottom:1px solid var(--line); display:flex; align-items:baseline; gap:14px; }
  header h1 { margin:0; font-size:22px; } header span { color:var(--muted); font-size:14px; }
  main { display:grid; grid-template-columns: 1fr 1fr; gap:20px; padding:20px 28px; }
  @media (max-width: 900px) { main { grid-template-columns: 1fr; } }
  .panel { background:var(--panel); border:1px solid var(--line); border-radius:12px; padding:16px 18px; }
  h2 { margin:0 0 10px; font-size:16px; }
  select, button { font:inherit; color:var(--text); background:#0b1324; border:1px solid var(--line); border-radius:8px; padding:7px 10px; }
  button { background:var(--accent); color:#111827; font-weight:600; border:none; cursor:pointer; }
  button:disabled { opacity:.6; cursor:wait; }
  textarea { width:100%; min-height:320px; resize:vertical; font:13px/1.45 ui-monospace, Menlo, Consolas, monospace;
             color:var(--text); background:#0b1324; border:1px solid var(--line); border-radius:8px; padding:10px; }
  .row { display:flex; gap:10px; align-items:center; margin-bottom:10px; flex-wrap:wrap; }
  #statement { white-space:pre-wrap; color:#cbd5e1; } .muted { color:var(--muted); font-size:13px; }
  #verdict { font-size:20px; font-weight:700; margin:6px 0; }
  .AC { color:var(--ok); } .WA, .RE, .CE, .IE { color:var(--bad); } .TLE, .MLE, .OLE { color:var(--warn); }
  table { width:100%; border-collapse:collapse; font-size:13px; margin-top:8px; }
  td, th { text-align:left; padding:5px 6px; border-bottom:1px solid var(--line); }
  pre { white-space:pre-wrap; background:#0b1324; border:1px solid var(--line); border-radius:8px; padding:10px; font-size:12px; max-height:220px; overflow:auto; }
</style>
</head>
<body>
<header><h1>Gavel</h1><span>sandboxed online judge: namespaces · seccomp · rlimits</span></header>
<main>
  <section class="panel">
    <div class="row"><select id="problem"></select><span class="muted" id="limits"></span></div>
    <div id="statement" class="muted">Loading problems…</div>
  </section>
  <section class="panel">
    <div class="row">
      <select id="language"></select>
      <button id="submit">Submit</button>
      <span class="muted" id="status"></span>
    </div>
    <textarea id="source" spellcheck="false"></textarea>
    <div id="verdict"></div>
    <div class="muted" id="summary"></div>
    <table id="tests"></table>
    <pre id="compile" hidden></pre>
  </section>
</main>
<script>
const $ = id => document.getElementById(id);
const templates = {
  cpp: '#include <bits/stdc++.h>\nusing namespace std;\n\nint main() {\n    long long a, b;\n    cin >> a >> b;\n    cout << a + b << "\\n";\n}\n',
  python: 'a, b = map(int, input().split())\nprint(a + b)\n'
};
async function api(path, opts) { const r = await fetch(path, opts); return [r.status, await r.json()]; }
function setText(el, text, cls) { el.textContent = text; if (cls !== undefined) el.className = cls; }

async function loadProblem() {
  const [, p] = await api('/api/problems/' + encodeURIComponent($('problem').value));
  setText($('statement'), p.statement || p.title);
  setText($('limits'), `${p.time_limit_ms} ms · ${p.memory_limit_mb} MB · ${p.tests} tests`);
}
async function init() {
  const [, problems] = await api('/api/problems');
  for (const p of problems) { const o = document.createElement('option'); o.value = p.id; o.textContent = p.title; $('problem').append(o); }
  const [, langs] = await api('/api/languages');
  for (const l of langs) { const o = document.createElement('option'); o.value = l.id; o.textContent = l.name; $('language').append(o); }
  $('source').value = templates[$('language').value] || '';
  $('language').onchange = () => { $('source').value = templates[$('language').value] || ''; };
  $('problem').onchange = loadProblem;
  await loadProblem();
}
function render(s) {
  const table = $('tests'); table.replaceChildren();
  if (s.status !== 'done') {
    setText($('verdict'), s.status === 'queued' ? `Queued (#${s.queue_position})` : 'Judging…', '');
    setText($('summary'), ''); $('compile').hidden = true; return;
  }
  setText($('verdict'), `${s.verdict} · ${s.verdict_name}`, s.verdict);
  setText($('summary'), `${s.tests_passed}/${s.tests_total} tests · ${s.time_ms} ms · ${(s.memory_kb/1024).toFixed(1)} MB` + (s.message ? ' · ' + s.message : ''));
  const head = table.insertRow(); for (const h of ['Test','Verdict','Time','Memory','Details']) { const th = document.createElement('th'); th.textContent = h; head.append(th); }
  for (const t of s.tests) {
    const r = table.insertRow();
    for (const [v, cls] of [[t.name], [t.verdict, t.verdict], [t.time_ms + ' ms'], [(t.memory_kb/1024).toFixed(1) + ' MB'], [t.message]]) {
      const c = r.insertCell(); c.textContent = v; if (cls) c.className = cls;
    }
  }
  $('compile').hidden = !s.compile_output; $('compile').textContent = s.compile_output || '';
}
$('submit').onclick = async () => {
  $('submit').disabled = true; setText($('status'), '');
  try {
    const [code, s] = await api('/api/submissions', { method: 'POST', headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({ problem: $('problem').value, language: $('language').value, source: $('source').value }) });
    if (code !== 202) { setText($('status'), s.error || ('error ' + code)); return; }
    render(s);
    let cur = s;
    while (cur.status !== 'done') { await new Promise(r => setTimeout(r, 300)); [, cur] = await api('/api/submissions/' + s.id); render(cur); }
    setText($('status'), 'submission #' + s.id);
  } catch (e) { setText($('status'), String(e)); }
  finally { $('submit').disabled = false; }
};
init();
</script>
</body>
</html>
)HTML";
}

}  // namespace gavel
