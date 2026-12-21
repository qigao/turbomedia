'use strict';

const fs = require('node:fs');
const { main } = require('../src/cli');

const mode = process.env.TURBO_CLI_FIXTURE_MODE || 'outcome';
const outcome = process.env.TURBO_CLI_FIXTURE_OUTCOME || 'PASS';
const tracePath = process.env.TURBO_CLI_FIXTURE_TRACE;

function trace(value) {
  if (tracePath) fs.appendFileSync(tracePath, value + '\n', 'utf8');
}

function dispatchSignal(signal) {
  trace(JSON.stringify({
    event: 'signal_dispatch', mode, signal,
    sigint_handlers: process.listenerCount('SIGINT'),
    sigterm_handlers: process.listenerCount('SIGTERM'),
  }));
  // Windows process.kill terminates the fixture before Node can run a handler.
  // Exercise the registered CLI listeners there and retain OS delivery on POSIX.
  if (process.platform === 'win32') {
    if (!process.emit(signal, signal)) throw new Error('Missing CLI signal handler');
  } else {
    process.kill(process.pid, signal);
  }
}

async function executeRun(options) {
  trace(JSON.stringify({
    event: 'started',
    outputDirectory: options.outputDirectory,
    runLabel: options.runLabel ?? null,
  }));

  if (mode === 'secret_error') {
    const secret = process.env.TURBO_CLI_FIXTURE_SECRET || 'fixture-secret';
    throw Object.assign(new Error(secret), { code: secret, outcome: 'ERROR', payload: secret });
  }

  if (mode === 'signal' || mode === 'double_signal') {
    // Keep the run alive while waiting for signal delivery and drain.
    const keepAlive = setInterval(() => {}, 1_000);
    setTimeout(() => dispatchSignal(mode === 'signal' ? 'SIGTERM' : 'SIGINT'), 25);
    return new Promise((resolve) => {
      const onAbort = () => {
        trace(JSON.stringify({ event: 'drain' }));
        if (mode === 'signal') {
          setTimeout(() => {
            clearInterval(keepAlive);
            resolve({ outcome: 'ERROR', run_id: 'run-signal' });
          }, 20);
        } else {
          setTimeout(() => dispatchSignal('SIGTERM'), 25);
        }
      };
      if (options.signal.aborted) onAbort();
      else options.signal.addEventListener('abort', onAbort, { once: true });
    });
  }

  return { outcome, run_id: 'run-fixture' };
}

main({
  argv: process.argv.slice(2),
  executeRun,
}).then((code) => {
  process.exitCode = code;
}).catch(() => {
  process.exitCode = 4;
});
