// Side-effect-free `status` implementation: report package identity,
// resolved project + plugin state, the resolved connection, and an
// optional live reachability probe.

import * as fs from 'fs';
import * as path from 'path';
import { PACKAGE_NAME, PACKAGE_VERSION } from '../version.js';
import { readUProject } from '../utils/project.js';
import { resolveConnection } from '../utils/config.js';
import { CloudSignIn } from '../utils/cloud-sign-in.js';
import { SIGN_IN_READ_LIMIT_MS } from '../utils/sign-in-store.js';
import { askWithRenewal, DEFAULT_PROBE_TIMEOUT_MS, describeServer, probePing, tokenProblem } from '../utils/probe.js';
import { asError } from '../utils/error.js';
import { blockingDialogOfProject } from './editor-modal.js';
import { listEditorDialogs } from './editor-dialogs.js';
import { editorsWritingProjectLog, zenPortConflictOfProject, type ZenPortConflict } from './editor-zen.js';
import { listProcesses, selectOpenEditors } from './close.js';
import type { StatusOptions, StatusReport } from './types.js';

/**
 * Gather status for an optional project. With no `projectDir`/`url`, returns
 * just package identity. With a project, resolves project + connection info
 * and (unless `noProbe`) probes the local MCP server. Never throws.
 */
export async function getStatus(opts: StatusOptions = {}): Promise<StatusReport> {
  const report: StatusReport = {
    kind: 'success',
    success: true,
    name: PACKAGE_NAME,
    version: PACKAGE_VERSION,
    connection: { url: '', source: 'none', hasToken: false },
  };

  let projectDir: string | undefined;
  let zenCheck: (() => ZenPortConflict | undefined) | undefined;
  if (opts.projectDir) {
    projectDir = path.resolve(opts.projectDir);
    const uproject = readUProject(projectDir);
    if (uproject) {
      // Key on the `.uplugin` descriptor, not the directory: a bare
      // `Plugins/UnrealMCP/` folder without the descriptor is not a usable
      // install (the OR'd dir-exists check was a strict superset and so
      // degenerated to dir-exists).
      const pluginInstalled = fs.existsSync(
        path.join(projectDir, 'Plugins', 'UnrealMCP', 'UnrealMCP.uplugin'),
      );
      report.project = {
        projectDir: uproject.projectDir,
        projectName: uproject.projectName,
        engineAssociation: uproject.engineAssociation || '(none)',
        pluginInstalled,
      };
      if (opts.detectEditor !== false) {
        const editors = selectOpenEditors((opts.listProcessesImpl ?? listProcesses)(), uproject.projectDir, uproject.uprojectPath);
        const pids = editors.map((p) => p.pid);
        // A new editor starts a new log: the project log speaks for a dialog only while an editor that writes it runs
        // (one started with -abslog, e.g. a `test` run, writes elsewhere and leaves an older log behind).
        const logWriters = editorsWritingProjectLog(editors, uproject);
        const writesProjectLog = logWriters.length > 0;
        // The plugin publishes the dialog on top with its buttons; the log line covers a plugin that does not.
        const dialogs = listEditorDialogs(uproject.projectDir, pids, opts.dialogIo);
        const modalDialog = dialogs[0]?.title ?? (writesProjectLog ? blockingDialogOfProject(uproject, opts.readLogTail) : undefined);
        // Checked after the probe: an editor that answers got past its Zen server (no holder lookup for it).
        if (writesProjectLog) {
          zenCheck = () => zenPortConflictOfProject(uproject, { readTail: opts.readLogTail, holder: opts.zenHolderImpl, listEditors: () => logWriters });
        }
        report.editor = {
          running: pids.length > 0,
          pids,
          ...(modalDialog !== undefined ? { modalDialog } : {}),
          ...(dialogs.length > 0 ? { dialogs } : {}),
        };
      }
    }
  }

  // Resolve a connection when we have either a project or an explicit URL.
  if (projectDir || opts.url) {
    try {
      // `status` answers in a few seconds: it waits for a locked credential store no longer than for the server. Reading the
      // store may take longer, when PowerShell starts slowly.
      const signIn = new CloudSignIn(opts.machineAuth, () => SIGN_IN_READ_LIMIT_MS, () => opts.probeTimeoutMs ?? DEFAULT_PROBE_TIMEOUT_MS);
      const conn = await resolveConnection({ projectDir, url: opts.url, token: opts.token }, signIn);
      report.connection = { url: conn.url, source: conn.source, hasToken: conn.token !== undefined };

      const badToken = opts.noProbe ? undefined : tokenProblem(conn.token);
      if (badToken) {
        report.reachable = false;
        report.probeReason = badToken;
      } else if (!opts.noProbe) {
        const probe = await askWithRenewal(conn, signIn, (token) =>
          probePing(conn.url, { token, timeoutMs: opts.probeTimeoutMs, fetchImpl: opts.fetchImpl }));
        report.connection.hasToken = conn.token !== undefined;
        report.reachable = probe.ok;
        report.probeReason = probe.ok ? undefined : probe.reason;
        report.server = describeServer(probe, { ...conn, projectDir });
      }
    } catch (err) {
      report.connection = { url: '', source: 'unresolved', hasToken: false };
      report.probeReason = asError(err).message;
    }
  }
  // An editor that answers got past its Zen server (another DDC node, or a dismissed message): no conflict to report.
  const zenPortConflict = report.editor && report.reachable !== true ? zenCheck?.() : undefined;
  if (report.editor && zenPortConflict) report.editor.zenPortConflict = zenPortConflict;

  return report;
}
