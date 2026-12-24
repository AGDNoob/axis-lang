import * as vscode from 'vscode';
import { AXIS_SYMBOLS, KEYWORD_DOCS } from './symbols';

// These are only keywords with the right text in front of and behind them, a
// variable may also have these names.
const CONTEXTUAL = new Map<string, { before: RegExp; after: RegExp }>([
    // name: type = alias other
    ['alias', {
        before: /=\s*$/,
        after: /^\s+(?!(?:and|or|as)\b)[A-Za-z_]/,
    }],
    // import file.axis
    ['import', {
        before: /^\s*$/,
        after: /^\s+(?!(?:and|or|as)\b)(?:\.\.\/|[A-Za-z_])/,
    }],
    // import name from file.axis
    ['from', {
        before: /^\s*import\s+\w[\w\s,]*\s$/,
        after: /^\s+(?:\.\.\/)*[A-Za-z_][\w/.]*\s*(?:$|\/\/|#)/,
    }],
    // export func, export const Name: enum, export Name: field
    ['export', {
        before: /^\s*$/,
        after: /^\s+(?:(?:func|const)\b|[A-Za-z_]\w*\s*:\s*(?:field|enum)\b)/,
    }],
]);

export function registerHover(context: vscode.ExtensionContext): void {
    const provider: vscode.HoverProvider = {
        provideHover(document, position) {
            const range = document.getWordRangeAtPosition(
                position,
                /[A-Za-z_][A-Za-z0-9_]*/,
            );
            if (!range) {
                return undefined;
            }
            const word = document.getText(range);

            const symbol = AXIS_SYMBOLS.find(s => s.name === word);
            if (symbol) {
                const md = new vscode.MarkdownString();
                md.appendCodeblock(symbol.signature, 'axis');
                md.appendMarkdown('\n' + symbol.summary);
                if (symbol.example) {
                    md.appendMarkdown('\n\n**Example:**');
                    md.appendCodeblock(symbol.example, 'axis');
                }
                return new vscode.Hover(md, range);
            }

            const place = CONTEXTUAL.get(word);
            if (place) {
                const line = document.lineAt(range.start.line).text;
                const before = line.slice(0, range.start.character);
                const after = line.slice(range.end.character);
                if (!place.before.test(before) || !place.after.test(after)) {
                    return undefined;
                }
            }

            const kw = KEYWORD_DOCS[word];
            if (kw) {
                const md = new vscode.MarkdownString();
                md.appendCodeblock(word, 'axis');
                md.appendMarkdown('\n' + kw);
                return new vscode.Hover(md, range);
            }

            return undefined;
        },
    };

    context.subscriptions.push(
        vscode.languages.registerHoverProvider('axis', provider),
    );
}
