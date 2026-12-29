// `--format text|json|ndjson` (shared CLI contract with unity-mcp-cli and godot-cli; it lives in
// @baizor/gamedev-cli-core).
//
// text:   the command prints for humans (unchanged behaviour).
// json:   stdout carries exactly one pretty-printed envelope; logs go to stderr.
// ndjson: progress lines `{"type":"progress",...}` on stderr, the envelope as one line on stdout.

import { Option } from 'commander';
import { CommandOutput as ContractOutput, OUTPUT_FORMATS, type EnvelopeError as ContractEnvelopeError } from '@baizor/gamedev-cli-core';
import { ExitCode, UsageError, type ExitCodeValue } from './exit-codes.js';
import { LEGAL_REFUSAL } from './legal-refusal.js';
import * as ui from './ui.js';

export { OUTPUT_FORMATS, formatFromArgv, isMachineFormat } from '@baizor/gamedev-cli-core';

/** Error codes of the envelope (UPPER_SNAKE). */
export type ErrorCode =
  | 'USAGE'
  | 'TOOL_FAILED'
  | 'UNREACHABLE'
  | 'TIMEOUT'
  | 'BUSY'
  | 'AWAITING_INPUT'
  | 'TESTS_FAILED'
  | 'TEST_RUN_ERROR'
  | 'NO_TESTS_RAN'
  | 'COMPILATION_FAILED'
  | 'PROJECT_OPEN'
  | 'NOT_FOUND'
  | 'INTERRUPTED'
  | 'NOT_AUTHENTICATED'
  | 'LEGAL_ACCEPTANCE_REQUIRED'
  | 'ERROR';

/** One envelope error (`{code, message, httpStatus?}`): the shared contract's, with this CLI's codes. */
export type EnvelopeError = ContractEnvelopeError<ErrorCode>;

/** The `--format` option; `extra` adds command-specific formats (e.g. `github` for `test`). */
export function formatOption(extra: readonly string[] = []): Option {
  return new Option('--format <format>', 'Output format').choices([...OUTPUT_FORMATS, ...extra]).default('text');
}

/** The exit code and error code of a failure kind shared by several commands. */
export const FAILURE = {
  usage: { exit: ExitCode.Usage, code: 'USAGE' },
  toolFailed: { exit: ExitCode.CommandFailed, code: 'TOOL_FAILED' },
  notFound: { exit: ExitCode.CommandFailed, code: 'NOT_FOUND' },
  /** No project at the path the command was given, or no tool by that name (HTTP 404). */
  projectNotFound: { exit: ExitCode.Usage, code: 'NOT_FOUND' },
  projectOpen: { exit: ExitCode.CommandFailed, code: 'PROJECT_OPEN' },
  compilationFailed: { exit: ExitCode.CommandFailed, code: 'COMPILATION_FAILED' },
  testRunError: { exit: ExitCode.CommandFailed, code: 'TEST_RUN_ERROR' },
  testsFailed: { exit: ExitCode.TestsFailed, code: 'TESTS_FAILED' },
  /** No test ran (none matched the filter): nothing was verified, so no verdict. */
  noTestsRan: { exit: ExitCode.CommandFailed, code: 'NO_TESTS_RAN' },
  /** Cloud mode with a sign-in that cannot be used (never switched to a local server). */
  notAuthenticated: { exit: ExitCode.CommandFailed, code: 'NOT_AUTHENTICATED' },
  /** The account must accept the new Terms first: no sign-in, retry or other editor lifts it. */
  legalAcceptanceRequired: { exit: LEGAL_REFUSAL.exitCode, code: LEGAL_REFUSAL.code },
  /** Ctrl+C / SIGTERM: not a verdict. */
  interrupted: { exit: ExitCode.Error, code: 'INTERRUPTED' },
  unreachable: { exit: ExitCode.Unreachable, code: 'UNREACHABLE' },
  timeout: { exit: ExitCode.Timeout, code: 'TIMEOUT' },
  busy: { exit: ExitCode.Busy, code: 'BUSY' },
  awaitingInput: { exit: ExitCode.AwaitingInput, code: 'AWAITING_INPUT' },
  error: { exit: ExitCode.Error, code: 'ERROR' },
} as const satisfies Record<string, { exit: ExitCodeValue; code: ErrorCode }>;

/** A failure kind; one classified from the server's HTTP answer carries its status (the envelope error's `httpStatus`). */
export type FailureKind = (typeof FAILURE)[keyof typeof FAILURE] & { readonly httpStatus?: number };

/**
 * Collects a command's errors and warnings and prints its result in the chosen format. In text mode errors and
 * warnings print as they come and the command prints its own result; in json/ndjson only the envelope reaches stdout.
 * `finish` sets the exit code and never exits the process, so the envelope goes out through `process.stdout.write`
 * and still flushes: no exit safety net is needed, and a process can run several commands (tests, programmatic use)
 * with one envelope each.
 */
export class CommandOutput extends ContractOutput<ErrorCode> {
  constructor(
    command: string,
    format = 'text',
    write: (text: string) => void = (text) => process.stdout.write(text),
    writeErr?: (text: string) => void,
  ) {
    super(command, format, { stdout: write, stderr: writeErr });
  }

  error(code: ErrorCode, message: string, httpStatus?: number): void {
    this.record(code, message, httpStatus);
    if (!this.machine) ui.error(message);
  }

  /** Record `failure` with `message` and finish with its exit code. */
  fail(failure: { exit: ExitCodeValue; code: ErrorCode; httpStatus?: number }, message: string, data: unknown = null): void {
    this.error(failure.code, message, failure.httpStatus);
    this.finish(failure.exit, data);
  }

  protected override printWarning(message: string): void {
    ui.warn(message);
  }
}

/** Throw a {@link UsageError} (exit 2) unless `value` is a whole number of at least `min`. */
export function parseWholeNumber(value: string, flagName: string, min: number): number {
  const parsed = /^\d+$/.test(value.trim()) ? Number.parseInt(value, 10) : Number.NaN;
  if (!Number.isSafeInteger(parsed) || parsed < min) {
    throw new UsageError(`${flagName} must be a whole number${min > 0 ? ` of at least ${min}` : ''}`);
  }
  return parsed;
}
