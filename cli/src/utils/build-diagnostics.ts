/** Lines that state why a UBT build failed. Source diagnostics (clang, MSVC, UHT) point at a file. */
const SOURCE_DIAGNOSTIC = [
  /:\d+(?::\d+)?:\s+(?:fatal\s+)?error:/i, // clang: File.cpp:11:38: error: …
  /\(\d+(?:,\d+)?\)\s*:\s+(?:fatal\s+)?error\b/i, // MSVC / UHT: File.cpp(11): error C2065: … / File.h(18): Error: …
];
const BUILD_DIAGNOSTIC = [
  /:\s+(?:fatal\s+)?error\s+(?:LNK|C)\d+:/i, // MSVC linker or a diagnostic without a location
  /^\s*ld: (?!warning)|^Undefined symbols for architecture|linker command failed/,
  /^\s*ERROR:\s|BuildException:|is not a valid platform to build|Unable to find valid SDK/,
];
/**
 * What a compiler prints under a diagnostic: clang's source excerpt (`11 |  code`, `   |  ^~~`), and the notes of clang
 * and MSVC (`File.cpp(3,33): note: …`), which name the project's line when the error itself is in an engine template.
 */
const NOTE = /(?::\d+(?::\d+)?:|\(\d+(?:,\d+)?\)\s*:)\s+note:/;
const EXCERPT = new RegExp(`^\\s*\\d*\\s+\\||${NOTE.source}`);
/** The next action's progress line or a warning: what follows is no longer about the last error. */
const EXCERPT_END = /^\s*\[\d+\/\d+\]|:\s+warning\b/i;
const MAX_EXCERPT_LINES = 6;
const MAX_EXCERPT_CHARS = 400;
const MAX_DIAGNOSTIC_LINES = 40;
const MAX_DIAGNOSTIC_CHARS = 6000;
const MAX_LINE_CHARS = 1000;

export interface UnrealBuildDiagnostics {
  /** Feed one output line (without its line break). */
  line(raw: string): void;
  /**
   * The failure message: the errors first, then the build log path and @p retry (what to do after fixing them).
   * The raw output tail is added when no source error was recognised, so a guessed toolchain line never hides the cause.
   */
  message(code: number | null, tail: string, retry?: string): string;
}

/**
 * Collects a failed build's diagnostics from the WHOLE output: in a large project the first error is printed
 * long before the build ends, so the last few KB of output hold only progress lines.
 */
export function createUnrealBuildDiagnostics(): UnrealBuildDiagnostics {
  const kept: Array<{ error: string; excerpt: string[] }> = [];
  const seen = new Set<string>();
  let chars = 0, errors = 0, sourceErrors = 0;
  /** The excerpt of the last error, while its lines still come. */
  let excerpt: string[] | undefined;
  let logFile: string | undefined, result: string | undefined;
  const shorten = (line: string, max: number): string => (line.length > max ? `${line.slice(0, max)}…` : line);
  /** The errors, with as much of their excerpts as the errors themselves leave room for. */
  const report = (): string => {
    let linesLeft = MAX_DIAGNOSTIC_LINES - kept.length, charsLeft = MAX_DIAGNOSTIC_CHARS - chars;
    return kept.flatMap(({ error, excerpt: under }) => [error, ...under.filter((line) => {
      if (linesLeft < 1 || line.length >= charsLeft) return false;
      linesLeft--;
      charsLeft -= line.length + 1;
      return true;
    })]).join('\n');
  };
  return {
    line(raw) {
      const line = raw.trimEnd();
      if (!line.trim()) return;
      const log = /^\s*Log file:\s*(.+)$/.exec(line);
      if (log) { logFile = log[1]!.trim(); return; }
      const res = /^\s*Result:\s*(.+)$/.exec(line);
      if (res) { result = res[1]!.trim(); return; }
      const source = SOURCE_DIAGNOSTIC.some((pattern) => pattern.test(line));
      if (source || BUILD_DIAGNOSTIC.some((pattern) => pattern.test(line))) {
        excerpt = undefined;
        if (seen.has(line)) return; // UBT can repeat an error in its summary
        seen.add(line);
        errors++;
        if (source) sourceErrors++;
        const error = shorten(line, MAX_LINE_CHARS);
        if (kept.length >= MAX_DIAGNOSTIC_LINES || chars + error.length > MAX_DIAGNOSTIC_CHARS) return;
        chars += error.length + 1;
        kept.push({ error, excerpt: (excerpt = []) });
      } else if (EXCERPT_END.test(line)) excerpt = undefined;
      else if (excerpt && EXCERPT.test(line)) {
        const text = shorten(line, MAX_EXCERPT_CHARS);
        if (excerpt.length < MAX_EXCERPT_LINES) excerpt.push(text);
        // A template's chain starts (MSVC) or ends (clang) with the project's line: keep its first notes and the last.
        else if (NOTE.test(line)) excerpt[MAX_EXCERPT_LINES - 1] = text;
      }
    },
    message(code, tail, retry = 'then build again') {
      const head = `Unreal C++ build failed (exit code ${code}${result ? `, ${result}` : ''}).`;
      const log = logFile ? `\nFull build log: ${logFile}` : '';
      const output = `\nLast build output:\n${tail.trim().slice(errors === 0 ? -4096 : -2048)}`;
      if (errors === 0) return `${head}${log}${output}`;
      const omitted = errors - kept.length;
      const more = omitted ? `\n… ${omitted} more error${omitted === 1 ? '' : 's'} in the build log.` : '';
      const next = sourceErrors ? "Fix the errors in the project's source files" : 'Fix the build problem above';
      return `${head}\n${errors} error${errors === 1 ? '' : 's'}:\n${report()}${more}\n${next}, ${retry}.${log}${sourceErrors ? '' : output}`;
    },
  };
}
