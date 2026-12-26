import { Command } from 'commander';
import { getStatus } from '../lib/status.js';
import { awaitingInputMessage, describeDialog } from '../lib/editor-dialogs.js';
import { isUnrealProjectDir } from '../utils/project.js';
import { ExitCode } from '../utils/exit-codes.js';
import { CommandOutput, FAILURE, formatOption } from '../utils/output.js';
import { serverStateText } from '../utils/probe.js';
import * as ui from '../utils/ui.js';

export const statusCommand = new Command('status')
  .description('Report package, project, plugin, running editor and live connection status (exit 18 when a modal dialog blocks the editor, 7 when it cannot start its Zen server; else 0, whatever the MCP server answers)')
  .option('-p, --path <dir>', 'Unreal project directory (defaults to cwd when it holds a .uproject)')
  .option('--url <url>', 'Explicit MCP server URL override')
  .option('--token <token>', 'Bearer token override')
  .option('--no-probe', 'Skip the live HTTP reachability probe')
  .addOption(formatOption())
  .action(async (opts: { path?: string; url?: string; token?: string; probe?: boolean; format: string }) => {
    const out = new CommandOutput('status', opts.format);
    const report = await getStatus({
      // Inside a project folder, report that project (as every other command does) without needing --path.
      projectDir: opts.path ?? (isUnrealProjectDir(process.cwd()) ? process.cwd() : undefined),
      url: opts.url,
      token: opts.token,
      noProbe: opts.probe === false,
    });
    const { kind: _kind, success: _success, ...data } = report;
    const modal = report.editor?.modalDialog;
    const dialogs = report.editor?.dialogs ?? [];
    const zen = report.editor?.zenPortConflict;

    if (!out.machine) {
      ui.info(`${report.name} v${report.version}`);
      if (report.project) {
        ui.heading('Project:');
        ui.label('name', report.project.projectName);
        ui.label('dir', report.project.projectDir);
        ui.label('engine', report.project.engineAssociation);
        ui.label('plugin', report.project.pluginInstalled ? 'installed' : 'not installed');
      }
      if (report.editor) {
        ui.heading('Editor:');
        ui.label('running', report.editor.running ? `yes (pid ${report.editor.pids.join(', ')})` : 'no');
        if (dialogs.length > 0) for (const d of dialogs) ui.label('blocked by', `modal dialog ${describeDialog(d)} (id ${d.id})`);
        else if (modal !== undefined) ui.label('blocked by', `modal dialog "${modal}"`);
        if (zen) {
          const pid = zen.holder?.pid ?? zen.pid;
          ui.label('blocked by', `Zen port ${zen.port} held by ${zen.holder?.name ?? 'another zenserver'}${pid !== undefined ? ` (pid ${pid})` : ''}`);
        }
      }
      if (report.connection.url) {
        ui.heading('Connection:');
        ui.label('url', report.connection.url);
        ui.label('source', report.connection.source);
        ui.label('token', report.connection.hasToken ? 'present' : 'none');
      } else if (report.connection.source === 'unresolved') {
        // A connection could not be resolved at all — surface why instead of
        // printing nothing (the reason is carried on probeReason).
        ui.heading('Connection:');
        ui.label('status', `could not resolve${report.probeReason ? ` (${report.probeReason})` : ''}`);
      }
      if (report.server) {
        ui.heading('MCP server:');
        ui.label('state', serverStateText(report.server));
        // A blocked editor is the cause: its own message below says what to do.
        if (report.server.message && modal === undefined && !zen) ui.warn(report.server.message);
      } else if (report.reachable === false) {
        ui.heading('MCP server:');
        ui.label('state', `not asked (${report.probeReason})`);
      }
    }

    if (modal !== undefined) {
      out.fail(
        FAILURE.awaitingInput,
        dialogs.length > 0 ? awaitingInputMessage(dialogs)
          : `The Unreal Editor is blocked by the modal dialog "${modal}": answer or close it in the editor, or restart the editor.`,
        data,
      );
      return;
    }
    if (zen) {
      out.fail(FAILURE.unreachable, zen.message, data);
      return;
    }
    out.finish(ExitCode.Success, data);
  });
