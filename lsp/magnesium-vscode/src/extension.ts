import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import {
    LanguageClient,
    LanguageClientOptions,
    ServerOptions,
    State,
    TransportKind,
} from 'vscode-languageclient/node';

type ServerState = 'starting' | 'running' | 'stopped';

let client: LanguageClient | undefined;
let clientStateListener: vscode.Disposable | undefined;
let serverState: ServerState = 'starting';
let serverProblem: string | undefined;
/* Starts and stops run one at a time, in the order they were asked for. */
let serverTask: Promise<void> = Promise.resolve();
let statusItem: vscode.StatusBarItem;

const RESTART_COMMAND = 'magnesium.restartServer';
const RUN_COMMAND = 'magnesium.run';
const TEST_COMMAND = 'magnesium.runTests';
const REPL_COMMAND = 'magnesium.startRepl';

/* The extension's ID before version 3.9.0. Both cannot run at once. */
const OLD_EXTENSION = 'temporary.magnesium-vscode';

function isMgDoc(document: vscode.TextDocument | undefined): boolean {
    return !!document && document.languageId === 'magnesium';
}

function updateStatus(document: vscode.TextDocument | undefined) {
    if (!isMgDoc(document)) {
        statusItem.hide();
        return;
    }

    if (serverState === 'starting') {
        statusItem.text = '$(sync~spin) Magnesium';
        statusItem.backgroundColor = undefined;
        statusItem.tooltip = 'Starting the Magnesium language server';
        statusItem.command = undefined;
    } else if (serverState === 'stopped') {
        statusItem.text = '$(error) Magnesium';
        statusItem.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
        statusItem.tooltip = `${serverProblem ?? 'The Magnesium language server is not running.'} Click to restart it.`;
        statusItem.command = RESTART_COMMAND;
    } else {
        const diagnostics = vscode.languages.getDiagnostics(document!.uri);
        const errors = diagnostics.filter(d => d.severity === vscode.DiagnosticSeverity.Error).length;
        statusItem.command = undefined;
        if (errors > 0) {
            statusItem.text = '$(error) Magnesium';
            statusItem.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
            statusItem.tooltip = `Magnesium LSP: ${errors} error(s)`;
        } else {
            statusItem.text = '$(check) Magnesium';
            statusItem.backgroundColor = undefined;
            statusItem.tooltip = 'Magnesium LSP active';
        }
    }
    statusItem.show();
}

function setServerState(state: ServerState, problem?: string) {
    serverState = state;
    serverProblem = problem;
    updateStatus(vscode.window.activeTextEditor?.document);
}

/* Finds a command the way the system would: a path is checked as given, and a
   bare name is looked up on PATH (with PATHEXT on Windows). */
function findExecutable(command: string): string | undefined {
    const extensions = process.platform === 'win32'
        ? ['', ...(process.env.PATHEXT ?? '.COM;.EXE;.BAT;.CMD').split(';').filter(ext => ext)]
        : [''];
    const isFile = (file: string) => {
        try {
            return fs.statSync(file).isFile();
        } catch {
            return false;
        }
    };
    const withExtension = (base: string) => extensions.map(ext => base + ext).find(isFile);

    if (path.isAbsolute(command)) return withExtension(command);
    for (const dir of (process.env.PATH ?? '').split(path.delimiter)) {
        if (!dir) continue;
        const found = withExtension(path.join(dir, command));
        if (found) return found;
    }
    return undefined;
}

async function showStartError(message: string): Promise<void> {
    const choice = await vscode.window.showErrorMessage(message, 'Open Settings', 'Retry');
    if (choice === 'Open Settings') {
        await vscode.commands.executeCommand('workbench.action.openSettings', 'magnesium.executablePath');
    } else if (choice === 'Retry') {
        await restartLanguageServer();
    }
}

function executableSetting(): string {
    const config = vscode.workspace.getConfiguration('magnesium');
    return config.get<string>('executablePath', 'magnesium').trim() || 'magnesium';
}

/* The magnesium executable, or undefined after showing that it cannot be found.
   A relative path with a directory part depends on the working directory, so
   only absolute paths and bare names are checked here. */
function interpreter(): string | undefined {
    const command = executableSetting();
    const relativePath = !path.isAbsolute(command) && /[\\/]/.test(command);
    if (relativePath || findExecutable(command)) return command;
    void showStartError(`Cannot find the Magnesium interpreter "${command}". Install Magnesium (mt install), or set magnesium.executablePath in the user settings to the magnesium executable.`);
    return undefined;
}

function folderOf(document: vscode.TextDocument | undefined): vscode.WorkspaceFolder | undefined {
    const folder = document && vscode.workspace.getWorkspaceFolder(document.uri);
    return folder ?? vscode.workspace.workspaceFolders?.[0];
}

/* Runs the interpreter in the terminal panel. A task starts a program without a
   shell, so a path needs no quotes. */
async function runInterpreter(name: string, args: string[], cwd: string,
                              folder: vscode.WorkspaceFolder | undefined): Promise<void> {
    const command = interpreter();
    if (!command) return;
    const task = new vscode.Task(
        { type: 'process' },
        folder ?? vscode.TaskScope.Global,
        name,
        'magnesium',
        new vscode.ProcessExecution(command, args, { cwd }),
    );
    task.presentationOptions = {
        reveal: vscode.TaskRevealKind.Always,
        panel: vscode.TaskPanelKind.Dedicated,
        focus: true,
        clear: true,
    };
    await vscode.tasks.executeTask(task);
}

async function runFile(uri?: vscode.Uri): Promise<void> {
    const document = uri
        ? await vscode.workspace.openTextDocument(uri)
        : vscode.window.activeTextEditor?.document;
    if (!document || !isMgDoc(document)) {
        void vscode.window.showErrorMessage('Open a Magnesium file to run it.');
        return;
    }
    /* A new file gets a name first, and nothing runs when that is cancelled. */
    if (document.isUntitled || document.isDirty) {
        if (!await document.save()) return;
    }
    const saved = document.isUntitled ? vscode.window.activeTextEditor?.document : document;
    if (!saved || saved.isUntitled || saved.uri.scheme !== 'file') return;
    const folder = vscode.workspace.getWorkspaceFolder(saved.uri);
    const cwd = folder?.uri.fsPath ?? path.dirname(saved.uri.fsPath);
    await runInterpreter(path.basename(saved.uri.fsPath), [saved.uri.fsPath], cwd, folder);
}

async function runTests(): Promise<void> {
    const document = vscode.window.activeTextEditor?.document;
    const folder = folderOf(document);
    if (!folder) {
        void vscode.window.showErrorMessage('Open a folder to run the tests in it.');
        return;
    }
    await vscode.workspace.saveAll(false);
    await runInterpreter('Tests', ['test'], folder.uri.fsPath, folder);
}

function startRepl(): void {
    const command = interpreter();
    if (!command) return;
    const terminal = vscode.window.createTerminal({
        name: 'Magnesium',
        shellPath: command,
        shellArgs: ['repl'],
        cwd: folderOf(vscode.window.activeTextEditor?.document)?.uri,
    });
    terminal.show();
}

async function stopLanguageServer(): Promise<void> {
    const oldClient = client;
    client = undefined;
    clientStateListener?.dispose();
    clientStateListener = undefined;
    if (!oldClient) return;
    try {
        await oldClient.dispose();
    } catch {
        /* A client that failed to start cannot be stopped; there is nothing to release. */
    }
}

async function startLanguageServer(): Promise<void> {
    await stopLanguageServer();

    const command = interpreter();
    if (!command) {
        setServerState('stopped', `Cannot find the Magnesium interpreter "${executableSetting()}".`);
        return;
    }

    const serverOptions: ServerOptions = {
        command,
        args: ['--lsp'],
        transport: TransportKind.stdio,
    };

    const clientOptions: LanguageClientOptions = {
        documentSelector: [{ scheme: 'file', language: 'magnesium' }],
    };

    const newClient = new LanguageClient(
        'magnesiumLanguageServer',
        'Magnesium Language Server',
        serverOptions,
        clientOptions,
    );
    client = newClient;
    clientStateListener = newClient.onDidChangeState(event => {
        if (client !== newClient) return;
        if (event.newState === State.Running) {
            setServerState('running');
        } else if (event.newState === State.Starting) {
            setServerState('starting');
        } else {
            setServerState('stopped', 'The Magnesium language server stopped.');
        }
    });

    setServerState('starting');
    try {
        await newClient.start();
    } catch (error) {
        /* The language client has already shown the error. */
        if (client === newClient) {
            const reason = error instanceof Error ? error.message : String(error);
            setServerState('stopped', `The Magnesium language server failed to start: ${reason}.`);
        }
    }
}

function restartLanguageServer(): Promise<void> {
    serverTask = serverTask.then(startLanguageServer, startLanguageServer);
    return serverTask;
}

/* Whether the extension is still installed under its old ID too. */
function hasOldExtension(): boolean {
    if (!vscode.extensions.getExtension(OLD_EXTENSION)) return false;
    void vscode.window.showWarningMessage(
        'An older Magnesium extension is installed. Uninstall it and reload the window to use this one.',
        'Uninstall',
    ).then(async choice => {
        if (choice !== 'Uninstall') return;
        await vscode.commands.executeCommand('workbench.extensions.uninstallExtension', OLD_EXTENSION);
        await vscode.commands.executeCommand('workbench.action.reloadWindow');
    });
    return true;
}

export async function activate(context: vscode.ExtensionContext) {
    if (hasOldExtension()) return;

    statusItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 0);
    context.subscriptions.push(statusItem);

    context.subscriptions.push(
        vscode.commands.registerCommand(RESTART_COMMAND, () => restartLanguageServer()),
        vscode.commands.registerCommand(RUN_COMMAND, runFile),
        vscode.commands.registerCommand(TEST_COMMAND, runTests),
        vscode.commands.registerCommand(REPL_COMMAND, startRepl),
    );

    context.subscriptions.push(
        vscode.window.onDidChangeActiveTextEditor(editor => updateStatus(editor?.document)),
    );

    context.subscriptions.push(
        vscode.languages.onDidChangeDiagnostics(event => {
            const active = vscode.window.activeTextEditor?.document;
            if (active && event.uris.some(uri => uri.toString() === active.uri.toString())) {
                updateStatus(active);
            }
        }),
    );

    context.subscriptions.push(
        vscode.workspace.onDidChangeConfiguration(async event => {
            if (event.affectsConfiguration('magnesium.executablePath')) {
                await restartLanguageServer();
            }
        }),
    );

    await restartLanguageServer();
    updateStatus(vscode.window.activeTextEditor?.document);
}

export async function deactivate(): Promise<void> {
    serverTask = serverTask.then(stopLanguageServer, stopLanguageServer);
    await serverTask;
}
