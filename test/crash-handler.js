// The fatal signal handler (src/crash_handler.cc) must report a native crash on stderr and as one
// JSON line on stdout, then still let the signal kill the process. It must stay out of the way of
// WebAssembly out-of-bounds traps, which V8 turns into exceptions through the same signal.
//
// Linux only: the handler is a no-op elsewhere.
var spawnSync = require('child_process').spawnSync;
var fs = require('fs');

if (process.platform !== 'linux') {
	console.log('pass');
	return;
}

function run(args, env) {
	var childEnv = {};
	for (var key in process.env) {
		childEnv[key] = process.env[key];
	}
	for (var key in env || {}) {
		childEnv[key] = env[key];
	}
	return spawnSync(process.execPath, args, { env: childEnv, encoding: 'utf8' });
}

function fail(message, result) {
	console.error(message + '\nstatus: ' + result.status + ', signal: ' + result.signal +
		'\nstdout: ' + result.stdout + '\nstderr: ' + result.stderr);
	process.exit(1);
}

function reportLine(result) {
	var lines = result.stdout.split('\n').filter(function(line) {
		return line.indexOf('"fibers::crash-handler"') !== -1;
	});
	return lines.length === 1 ? JSON.parse(lines[0]) : null;
}

function expectReport(name, result, check, signal) {
	signal = signal || 'SIGSEGV';
	if (result.signal !== signal) {
		fail(name + ': expected the process to die from ' + signal, result);
	}
	if (result.stderr.indexOf('fibers crash handler: fatal signal ' + signal) === -1 ||
			result.stderr.indexOf('==== end of fibers crash report') === -1) {
		fail(name + ': expected a text report on stderr', result);
	}
	var report = reportLine(result);
	if (!report || report.level !== 'fatal' || report.details.signal !== signal ||
			!Array.isArray(report.details.frames) || report.details.frames.length === 0) {
		fail(name + ': expected one JSON report line on stdout', result);
	}
	if (check) {
		check(report, result);
	}
}

// 1. A SIGSEGV sent while a fiber is running.
var killScript =
	"var Fiber = require('fibers');" +
	"Fiber(function() { process.kill(process.pid, 'SIGSEGV'); setTimeout(function() {}, 5000); }).run();";
expectReport('kill', run(['-e', killScript]), function(report) {
	if (report.details.code !== 'SI_USER') {
		fail('kill: expected code SI_USER, got ' + report.details.code, { stdout: '', stderr: '' });
	}
});

// SIGTRAP is what __builtin_trap() raises on arm64.
expectReport('trap', run(['-e', killScript.replace('SIGSEGV', 'SIGTRAP')]), null, 'SIGTRAP');

// The report must survive a log reader that is behind: libuv makes the stdout pipe non-blocking, so
// with a full pipe a plain write() fails with EAGAIN. Goes through sh to get a real pipe.
var backedUpScript = "process.stdout.write('x'.repeat(400000));" + killScript;
var backedUp = spawnSync('sh', ['-c', '"$0" -e "$1" | (sleep 1; cat)', process.execPath, backedUpScript],
	{ encoding: 'utf8' });
var backedUpReport = backedUp.stdout.slice(backedUp.stdout.indexOf('{"level":"fatal"'));
if (backedUpReport.indexOf('"fibers::crash-handler"') === -1 || backedUpReport.slice(-4) !== ']}}\n') {
	fail('backed up stdout: expected a complete JSON report', {
		status: backedUp.status, signal: backedUp.signal, stderr: backedUp.stderr,
		stdout: '(' + backedUp.stdout.length + ' bytes) ...' + backedUp.stdout.slice(-200),
	});
}
JSON.parse(backedUpReport);

// 2. FIBERS_CRASH_HANDLER=0 turns it off: same death, no report.
var disabled = run(['-e', killScript], { FIBERS_CRASH_HANDLER: '0' });
if (disabled.signal !== 'SIGSEGV' || disabled.stderr.indexOf('fibers crash handler') !== -1 ||
		reportLine(disabled)) {
	fail('disabled: expected a plain SIGSEGV with no report', disabled);
}

// 3. WebAssembly out-of-bounds loads still throw, on the main thread and in a fiber, with no report.
// Module: one page of memory and f() = i32.load(65536), one byte past the end.
var wasmScript =
	"var Fiber = require('fibers');" +
	"var bytes = new Uint8Array([0,97,115,109,1,0,0,0, 1,5,1,96,0,1,127, 3,2,1,0, 5,3,1,0,1," +
	"  7,5,1,1,102,0,0, 10,11,1,9,0,65,128,128,4,40,2,0,11]);" +
	"var f = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.f;" +
	"function oob() { try { f(); return 'no trap'; } catch (e) { return e instanceof WebAssembly.RuntimeError ? 'ok' : String(e); } }" +
	"var main = oob(), fiber;" +
	"Fiber(function() { fiber = oob(); }).run();" +
	"console.log(main + ' ' + fiber);";
var wasm = run(['-e', wasmScript]);
if (wasm.status !== 0 || wasm.stdout !== 'ok ok\n' || wasm.stderr !== '') {
	fail('wasm: expected out-of-bounds loads to throw RuntimeError without a report', wasm);
}

// 4. A real fault from the kernel: let V8 believe the main stack is far larger than it is, then
// recurse. Only meaningful with a finite stack rlimit.
var limits = fs.readFileSync('/proc/self/limits', 'utf8');
if (!/^Max stack size\s+unlimited/m.test(limits)) {
	var overflow = run(['--stack-size=200000', '-e',
		"require('fibers'); function f(n) { return n === 0 ? 0 : f(n + 1) + 1; } f(1);"]);
	expectReport('overflow', overflow, function(report) {
		if (report.details.code !== 'SEGV_MAPERR' && report.details.code !== 'SEGV_ACCERR') {
			fail('overflow: expected a kernel SEGV code, got ' + report.details.code, overflow);
		}
		if (report.details.thread !== 'main') {
			fail('overflow: expected the main thread, got ' + report.details.thread, overflow);
		}
	});
}

console.log('pass');
