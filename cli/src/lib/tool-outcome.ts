// Map a tool call's outcome to the shared exit-code contract (utils/exit-codes.ts). Pure.

import {
  classifyEditorStartFailure,
  serverErrorText,
  type EditorSessionErrorReason,
} from '@baizor/gamedev-cli-core';
import { modalDialogInToolError } from './editor-modal.js';
import { classifyToolFailure as classifySharedToolFailure, type ToolFailureKind } from '../utils/legal-refusal.js';
import { FAILURE, type FailureKind } from '../utils/output.js';
import { isToolSuccess } from './session.js';
import type { RunToolFailure } from './types.js';
import type { RunToolSessionResult } from './run-tool-session.js';

export type { FailureKind };

/**
 * A failed call's own error (the server answers a tool error as `{ "error": "<text>" }`), else the HTTP reason. A text
 * body (a proxy's HTML page) is not a message.
 */
export function toolErrorText(failure: RunToolFailure): string {
  // The message of a refused sign-in has the server's text and what to do.
  if (failure.httpStatus === 401) return failure.message;
  return (typeof failure.data === 'string' ? undefined : serverErrorText(failure.data)) ?? failure.message;
}

/** Leads the message of a call whose editor could not start because the project's C++ does not compile. */
export const NOT_STARTED_BUILD =
  'The project\'s C++ code does not compile, so no editor was started (fix it; `unreal-mcp-cli compile` rebuilds without an editor):';

/** This CLI's failure kind of each shared error code. */
const KIND_OF: Record<ToolFailureKind['code'], FailureKind> = {
  USAGE: FAILURE.usage,
  NOT_FOUND: FAILURE.projectNotFound,
  NOT_AUTHENTICATED: FAILURE.notAuthenticated,
  LEGAL_ACCEPTANCE_REQUIRED: FAILURE.legalAcceptanceRequired,
  TOOL_FAILED: FAILURE.toolFailed,
  COMPILATION_FAILED: FAILURE.compilationFailed,
  UNREACHABLE: FAILURE.unreachable,
  TIMEOUT: FAILURE.timeout,
  BUSY: FAILURE.busy,
  ERROR: FAILURE.error,
};

/** The shared class as this CLI's failure kind, keeping the server's HTTP status. */
function kindOf(shared: ToolFailureKind, kind: FailureKind = KIND_OF[shared.code]): FailureKind {
  return shared.httpStatus === undefined ? kind : { ...kind, httpStatus: shared.httpStatus };
}

/**
 * Exit / error code of a failed tool call: the shared table of all three engine CLIs (`classifyToolFailure` in
 * @baizor/gamedev-cli-core, keyed on the server's HTTP status), plus AWAITING_INPUT for a tool error that names the
 * modal dialog blocking the editor.
 */
export function classifyToolFailure(failure: RunToolFailure): FailureKind {
  const shared = classifySharedToolFailure(failure);
  if (shared.code === 'TOOL_FAILED' && modalDialogInToolError(toolErrorText(failure)) !== undefined) return kindOf(shared, FAILURE.awaitingInput);
  return kindOf(shared);
}

/**
 * The error text of a tool response that reports `status: "error"` (the call itself succeeded over HTTP), else
 * `undefined`.
 */
export function toolResponseError(data: unknown): string | undefined {
  if (isToolSuccess(data)) return undefined;
  const { texts } = textBlocks(data);
  if (texts.length > 0) return texts.join('\n');
  const error = (data as { error?: unknown } | null)?.error;
  return typeof error === 'string' && error ? error : 'The tool reported an error.';
}

/**
 * The text of a tool answer whose content is all text blocks, joined; `undefined` for any other answer (an image, no
 * content), which keeps its JSON.
 */
export function toolResponseText(data: unknown): string | undefined {
  const { texts, blocks } = textBlocks(data);
  return texts.length > 0 && texts.length === blocks ? texts.join('\n') : undefined;
}

/**
 * A tool answer for the text-mode JSON print: each image or audio block's base64 `data` (a screenshot is megabytes) is
 * replaced by a note naming its size; everything else is kept. `--format json` keeps the data. Pure.
 */
export function withoutImageData(data: unknown): unknown {
  const content = (data as { content?: unknown } | null | undefined)?.content;
  if (!Array.isArray(content)) return data;
  return {
    ...(data as object),
    content: content.map((block: { type?: string; data?: unknown } | null) =>
      (block?.type === 'image' || block?.type === 'audio') && typeof block.data === 'string'
        ? { ...block, data: `<${block.data.length} base64 chars omitted: --format json keeps them>` }
        : block,
    ),
  };
}

/** The text blocks of a tool answer's `content`, and how many blocks it has in all. */
function textBlocks(data: unknown): { texts: string[]; blocks: number } {
  const content = (data as { content?: unknown } | null | undefined)?.content;
  const blocks = Array.isArray(content) ? (content as Array<{ type?: string; text?: unknown } | null>) : [];
  const texts = blocks.filter((c) => c?.type === 'text' && typeof c.text === 'string').map((c) => c!.text as string);
  return { texts, blocks: blocks.length };
}

/** Exit / error code of a tool response with `status: "error"`. */
export function classifyToolResponseError(text: string): FailureKind {
  return modalDialogInToolError(text) !== undefined ? FAILURE.awaitingInput : FAILURE.toolFailed;
}

/**
 * The failure of a session-aware call that never reached a tool (no editor could be started, or the cloud sign-in was
 * rejected), with its message; `undefined` when the tool was called. `subject` names what was called.
 */
export function sessionOutcomeFailure(
  outcome: Pick<RunToolSessionResult, 'sessionFailure' | 'signInRequired'>,
  subject: string,
): { kind: FailureKind; message: string } | undefined {
  const failure = outcome.sessionFailure;
  if (failure) {
    return {
      kind: classifySessionFailure(failure.reason, failure.invalidInput, failure.buildFailed),
      message: failure.buildFailed ? `${NOT_STARTED_BUILD} ${failure.message}` : `No ready Unreal Editor for ${subject}: ${failure.message}`,
    };
  }
  if (outcome.signInRequired) return { kind: FAILURE.notAuthenticated, message: outcome.signInRequired };
  return undefined;
}

/** A warning when `--once` could not close the editor the call started. */
export function editorCloseWarning(outcome: Pick<RunToolSessionResult, 'closed'>): string | undefined {
  const closed = outcome.closed;
  if (!closed || closed.kind === 'closed' || closed.kind === 'not-owned') return undefined;
  return `The editor this call started did not close (${closed.kind}${'message' in closed ? `: ${closed.message}` : ''}).`;
}

/** Exit / error code of a session that could not provide a ready editor. */
export function classifySessionFailure(reason: EditorSessionErrorReason | undefined, invalidInput = false, buildFailed = false): FailureKind {
  // No project at the path / a bad --url: nothing to start (NOT_FOUND); the pre-launch C++ build failed
  // (COMPILATION_FAILED); another call holds the start lock (BUSY); else UNREACHABLE.
  return kindOf(classifyEditorStartFailure({ projectNotFound: invalidInput, buildFailed, sessionReason: reason }));
}
