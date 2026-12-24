import * as vscode from 'vscode';
import * as cp from 'child_process';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';

// Strip ANSI colour codes from compiler output.
const ANSI_RE = /\x1b\[[0-9;]*m/g;

// "import path/to/file.axis" and "import a, b as c from path/to/file.axis".
const IMPORT_RE =
    /^(\s*import\s+(?:\w[\w\s,]*\sfrom\s+)?)((?:\.\.\/)*[A-Za-z_]\w*(?:\/[A-Za-z_]\w*)*\.axis)\b/;

interface CompilerInvocation {
    command: string;
    args: string[];
    cwd: string | undefined;
}

interface ImportLine {
    file: string;
    range: vscode.Range;
}

export class AxisLinter {
    private running = new Map<string, cp.ChildProcess>();
    // Compilers that do not know "check --stdin" (1.3.1 and before).
    private noStdin = new Set<string>();
    private tempCount = 0;

    constructor(private readonly collection: vscode.DiagnosticCollection) {}

    public lint(doc: vscode.TextDocument): void {
        if (doc.languageId !== 'axis') {
            return;
        }
        if (doc.uri.scheme !== 'file') {
            return;
        }

        const cfg = vscode.workspace.getConfiguration('axis', doc.uri);
        if (!cfg.get<boolean>('enableLinter', true)) {
            this.collection.delete(doc.uri);
            return;
        }

        // Send unsaved content through stdin so we always lint the buffer, not
        // the last-saved version. The compiler still gets the real path, it
        // needs it to find imports. Old compilers get a temp file instead.
        const compiler = this.findCompiler(doc);
        let target = doc.fileName;
        let tempFile: string | undefined;
        let input: string | undefined;
        if (!doc.isDirty) {
            // Ask again after the next change, the compiler may be updated
            // while the editor is open.
            this.noStdin.delete(compiler);
        } else if (!this.noStdin.has(compiler)) {
            input = doc.getText();
        } else {
            tempFile = path.join(
                os.tmpdir(),
                `axis_lint_${process.pid}_${this.tempCount++}.axis`,
            );
            try {
                fs.writeFileSync(tempFile, doc.getText());
                target = tempFile;
            } catch {
                tempFile = undefined;
                target = doc.fileName;
            }
        }

        const invocation = this.buildInvocation(
            doc,
            compiler,
            target,
            input !== undefined,
        );

        const key = doc.uri.toString();
        const prev = this.running.get(key);
        this.running.delete(key);
        if (prev && !prev.killed) {
            try {
                prev.kill();
            } catch {
                // ignore
            }
        }

        let child: cp.ChildProcess;
        try {
            child = cp.spawn(invocation.command, invocation.args, {
                cwd: invocation.cwd,
                windowsHide: true,
            });
        } catch (err) {
            this.cleanupTemp(tempFile);
            this.reportLauncherFailure(doc, err);
            return;
        }
        this.running.set(key, child);

        let output = '';
        child.stdout?.on('data', (chunk: Buffer) => {
            output += chunk.toString();
        });
        child.stderr?.on('data', (chunk: Buffer) => {
            output += chunk.toString();
        });
        child.on('error', err => {
            this.cleanupTemp(tempFile);
            if (this.running.get(key) !== child) {
                return;
            }
            this.running.delete(key);
            this.reportLauncherFailure(doc, err);
        });
        child.on('close', () => {
            this.cleanupTemp(tempFile);
            if (this.running.get(key) !== child) {
                // Replaced by a newer run, or it could not be started.
                return;
            }
            this.running.delete(key);
            const clean = output.replace(ANSI_RE, '');
            if (
                input !== undefined &&
                /unknown option '--stdin'/.test(clean)
            ) {
                this.noStdin.add(compiler);
                this.lint(doc);
                return;
            }
            const diags = this.parse(clean, target, doc);
            this.collection.set(doc.uri, diags);
        });
        // The compiler may exit before it has read everything (EPIPE).
        child.stdin?.on('error', () => undefined);
        child.stdin?.end(input ?? '');
    }

    /** Lint the other open documents with imports, they may use the saved file. */
    public lintImporters(saved: vscode.TextDocument): void {
        if (saved.languageId !== 'axis') {
            return;
        }
        for (const doc of vscode.workspace.textDocuments) {
            if (
                doc !== saved &&
                doc.languageId === 'axis' &&
                findImports(doc).length > 0
            ) {
                this.lint(doc);
            }
        }
    }

    private findCompiler(doc: vscode.TextDocument): string {
        const cfg = vscode.workspace.getConfiguration('axis', doc.uri);
        const configuredPath = (cfg.get<string>('compilerPath') ?? '').trim();
        return configuredPath || this.discoverCompiler(doc);
    }

    private buildInvocation(
        doc: vscode.TextDocument,
        compiler: string,
        target: string,
        stdin: boolean,
    ): CompilerInvocation {
        const cfg = vscode.workspace.getConfiguration('axis', doc.uri);
        const useWsl = cfg.get<boolean>('useWsl', false);
        const extraArgs = cfg.get<string[]>('checkArgs', []) ?? [];
        const checkArgs = ['check', ...extraArgs, ...(stdin ? ['--stdin'] : [])];
        const workspaceFolder = vscode.workspace.getWorkspaceFolder(doc.uri);
        const cwd = workspaceFolder?.uri.fsPath;

        if (useWsl) {
            const wslTarget = toWslPath(target);
            const wslCompiler = toWslPath(compiler);
            return {
                command: 'wsl',
                args: [wslCompiler, ...checkArgs, wslTarget],
                cwd,
            };
        }

        return {
            command: compiler,
            args: [...checkArgs, target],
            cwd,
        };
    }

    private discoverCompiler(doc: vscode.TextDocument): string {
        const exe = process.platform === 'win32' ? 'axis.exe' : 'axis';
        const folder = vscode.workspace.getWorkspaceFolder(doc.uri);
        if (folder) {
            const candidates = [
                path.join(folder.uri.fsPath, 'axcc', exe),
                path.join(folder.uri.fsPath, exe),
            ];
            for (const c of candidates) {
                if (fs.existsSync(c)) {
                    return c;
                }
            }
        }
        return exe;
    }

    private cleanupTemp(tempFile: string | undefined): void {
        if (!tempFile) {
            return;
        }
        try {
            fs.unlinkSync(tempFile);
        } catch {
            // ignore
        }
    }

    private reportLauncherFailure(
        doc: vscode.TextDocument,
        err: unknown,
    ): void {
        const msg = err instanceof Error ? err.message : String(err);
        const range = new vscode.Range(0, 0, 0, 0);
        const diag = new vscode.Diagnostic(
            range,
            `axcc could not be launched: ${msg}. Set "axis.compilerPath" in settings.`,
            vscode.DiagnosticSeverity.Warning,
        );
        diag.source = 'axcc';
        this.collection.set(doc.uri, [diag]);
    }

    /**
     * Parse axcc's human-readable diagnostic output.
     *
     * Expected blocks look like:
     *
     *   File "<path>", line N
     *       <source line>
     *       <spaces>^
     *     Error: <message>
     *
     * Multiple blocks are separated by blank lines. A trailing summary line
     * ("N errors found in <path>") is ignored.
     *
     * Errors in imported files are shown at the line that imports the file.
     */
    private parse(
        text: string,
        target: string,
        doc: vscode.TextDocument,
    ): vscode.Diagnostic[] {
        const diags: vscode.Diagnostic[] = [];
        const lines = text.split(/\r?\n/);
        const imports = findImports(doc);
        const folder = path.dirname(target);

        for (let i = 0; i < lines.length; i++) {
            const headerMatch = /^\s*File\s+"(.+?)",\s+line\s+(\d+)\s*$/.exec(
                lines[i],
            );
            if (!headerMatch) {
                continue;
            }
            const rawFile = headerMatch[1];
            // Go through the relative path, only the folder of the document can
            // have characters that are not readable in the output.
            const reportedFile = path.resolve(
                folder,
                path.relative(asciiPath(folder), asciiPath(fromWslPath(rawFile))),
            );
            const isTarget = samePath(reportedFile, target);
            if (!isTarget && imports.length === 0) {
                continue;
            }

            const line = parseInt(headerMatch[2], 10);
            const lookahead = Math.min(i + 8, lines.length);

            let col = 1;
            for (let j = i + 1; j < lookahead; j++) {
                const caretIdx = lines[j].indexOf('^');
                if (caretIdx >= 0 && lines[j].trimStart().startsWith('^')) {
                    // Source lines are printed with a 4-space indent; the
                    // caret line uses the same indent. Column is 1-based.
                    col = Math.max(1, caretIdx - 3);
                    break;
                }
            }

            let severity = vscode.DiagnosticSeverity.Error;
            let message = '';
            for (let j = i + 1; j < lookahead; j++) {
                const sevMatch = /^\s*(Error|Warning|Note|Hint):\s*(.+)$/.exec(
                    lines[j],
                );
                if (sevMatch) {
                    const label = sevMatch[1].toLowerCase();
                    severity =
                        label === 'warning'
                            ? vscode.DiagnosticSeverity.Warning
                            : label === 'note' || label === 'hint'
                              ? vscode.DiagnosticSeverity.Information
                              : vscode.DiagnosticSeverity.Error;
                    message = sevMatch[2].trim();
                    break;
                }
            }
            if (!message) {
                continue;
            }

            if (isTarget) {
                diags.push(
                    this.makeDiagnostic(doc, line, col, severity, message),
                );
            } else if (severity === vscode.DiagnosticSeverity.Error) {
                diags.push(
                    this.makeImportDiagnostic(
                        doc,
                        imports,
                        reportedFile,
                        line,
                        col,
                        message,
                    ),
                );
            }
        }

        return diags;
    }

    private makeDiagnostic(
        doc: vscode.TextDocument,
        line: number,
        col: number,
        severity: vscode.DiagnosticSeverity,
        message: string,
    ): vscode.Diagnostic {
        const lineIdx = Math.max(0, Math.min(line - 1, doc.lineCount - 1));
        const lineText = doc.lineAt(lineIdx).text;
        const startCol = Math.max(0, Math.min(col - 1, lineText.length));
        let endCol = startCol;
        while (endCol < lineText.length && /[A-Za-z0-9_]/.test(lineText[endCol])) {
            endCol++;
        }
        if (endCol === startCol) {
            endCol = Math.min(startCol + 1, Math.max(lineText.length, startCol + 1));
        }
        const range = new vscode.Range(lineIdx, startCol, lineIdx, endCol);
        const diag = new vscode.Diagnostic(range, message, severity);
        diag.source = 'axcc';
        return diag;
    }

    private makeImportDiagnostic(
        doc: vscode.TextDocument,
        imports: ImportLine[],
        file: string,
        line: number,
        col: number,
        message: string,
    ): vscode.Diagnostic {
        // The file may also be imported by one of the imported files, then
        // there is no line for it in this document.
        const imported =
            imports.find(i => samePath(i.file, file)) ??
            imports.find(
                i => samePath(path.basename(i.file), path.basename(file)),
            ) ??
            imports[0];
        const name = path
            .relative(path.dirname(doc.fileName), file)
            .replace(/\\/g, '/');
        const diag = new vscode.Diagnostic(
            imported.range,
            `${name}, line ${line}: ${message}`,
            vscode.DiagnosticSeverity.Error,
        );
        diag.source = 'axcc';
        // Makes it possible to jump to the mistake.
        diag.relatedInformation = [
            new vscode.DiagnosticRelatedInformation(
                new vscode.Location(
                    vscode.Uri.file(file),
                    new vscode.Position(Math.max(0, line - 1), col - 1),
                ),
                message,
            ),
        ];
        return diag;
    }
}

function findImports(doc: vscode.TextDocument): ImportLine[] {
    const imports: ImportLine[] = [];
    const folder = path.dirname(doc.fileName);
    for (let i = 0; i < doc.lineCount; i++) {
        const m = IMPORT_RE.exec(doc.lineAt(i).text);
        if (m) {
            const start = m[1].length;
            imports.push({
                file: path.join(folder, m[2]),
                range: new vscode.Range(i, start, i, start + m[2].length),
            });
        }
    }
    return imports;
}

/**
 * On Windows the compiler prints paths in the code page of the system, where
 * other characters than ASCII are not readable or replaced by "?". Imported
 * files only have ASCII names, so these characters are left out of comparisons.
 */
function asciiPath(p: string): string {
    return path.resolve(p).replace(/[?\u0080-\uffff]+/g, '?');
}

/** Windows: "C:\\a\\b.axis" and "c:/a/x/../b.axis" are the same file. */
function samePath(a: string, b: string): boolean {
    const [x, y] = [asciiPath(a), asciiPath(b)];
    return process.platform === 'win32'
        ? x.toLowerCase() === y.toLowerCase()
        : x === y;
}

function toWslPath(p: string): string {
    if (!p) {
        return p;
    }
    if (process.platform !== 'win32') {
        return p;
    }
    const driveMatch = /^([A-Za-z]):[\\/](.*)$/.exec(p);
    if (driveMatch) {
        const drive = driveMatch[1].toLowerCase();
        const rest = driveMatch[2].replace(/\\/g, '/');
        return `/mnt/${drive}/${rest}`;
    }
    return p.replace(/\\/g, '/');
}

function fromWslPath(p: string): string {
    if (!p) {
        return p;
    }
    if (process.platform !== 'win32') {
        return p;
    }
    const match = /^\/mnt\/([a-zA-Z])\/(.*)$/.exec(p);
    if (match) {
        return `${match[1].toUpperCase()}:\\${match[2].replace(/\//g, '\\')}`;
    }
    return p;
}
