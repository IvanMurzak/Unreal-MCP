import { Command } from 'commander';
import { waitForReady } from '../lib/wait-for-ready.js';
import { ExitCode } from '../utils/exit-codes.js';
import { CommandOutput, FAILURE, formatOption, parseWholeNumber } from '../utils/output.js';
import { isUnrealProjectDir } from '../utils/project.js';
import * as ui from '../utils/ui.js';

export const waitForReadyCommand = new Command('wait-for-ready')
  .description('Block until the project\'s editor answers a ping through its MCP server (exit 14 on timeout, 4 at once when the account must accept the new Terms first, 7 when the project\'s editor cannot start its Zen server)')
  .option('-p, --path <dir>', 'Unreal project directory (defaults to cwd)')
  .option('--url <url>', 'Explicit MCP server URL override')
  .option('--token <token>', 'Bearer token override')
  .option('--timeout <ms>', 'Overall timeout in ms (default 120000)')
  .option('--interval <ms>', 'Poll interval in ms (default 2000)')
  .addOption(formatOption())
  .action(async (opts: { path?: string; url?: string; token?: string; timeout?: string; interval?: string; format: string }) => {
    const out = new CommandOutput('wait-for-ready', opts.format);
    const timeoutMs = opts.timeout === undefined ? undefined : parseWholeNumber(opts.timeout, '--timeout', 1);
    const intervalMs = opts.interval === undefined ? undefined : parseWholeNumber(opts.interval, '--interval', 1);
    const spinner = out.machine ? null : ui.startSpinner('Waiting for Unreal MCP server...');
    const result = await waitForReady({
      projectDir: opts.path ?? (isUnrealProjectDir(process.cwd()) ? process.cwd() : undefined),
      url: opts.url,
      token: opts.token,
      timeoutMs,
      intervalMs,
      onProgress: (e) => {
        if (e.phase === 'info' || e.phase === 'start') {
          out.progress(e.message);
          if (spinner) spinner.text = e.message;
        }
      },
    });
    const data = { url: result.url, elapsedMs: result.elapsedMs, attempts: result.attempts };
    const failed = result.kind === 'failure' && result.server ? { ...data, server: result.server } : data;
    if (result.kind === 'failure' && result.zenPortConflict) {
      spinner?.error(result.lastReason);
      out.record(FAILURE.unreachable.code, result.lastReason);
      out.finish(FAILURE.unreachable.exit, { ...failed, zenPortConflict: result.zenPortConflict });
      return;
    }
    if (result.kind === 'failure' && result.server?.state === 'legal-acceptance-required') {
      const { code, exit } = FAILURE.legalAcceptanceRequired;
      spinner?.error(result.error.message);
      out.record(code, result.error.message, result.server.httpStatus);
      out.finish(exit, failed);
      return;
    }
    if (result.kind === 'failure' && result.invalidInput) {
      const message = `Cannot wait for the MCP server: ${result.lastReason}`;
      spinner?.error(message);
      out.record(FAILURE.usage.code, message);
      out.finish(FAILURE.usage.exit, data);
      return;
    }
    if (result.kind === 'failure') {
      const message = `Not ready after ${result.elapsedMs}ms (${result.attempts} attempts): ${result.server?.message ?? result.lastReason}`;
      spinner?.error(message);
      out.record(FAILURE.timeout.code, message);
      out.finish(FAILURE.timeout.exit, failed);
      return;
    }
    spinner?.success(`Ready after ${result.elapsedMs}ms (${result.attempts} attempt(s)) — ${result.url}`);
    out.finish(ExitCode.Success, data);
  });
