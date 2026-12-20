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

    const config = vscode.workspace.getConfiguration('magnesium');
    const command = config.get<string>('executablePath', 'magnesium').trim() || 'magnesium';

    /* A relative path with a directory part depends on the server's working
       directory, so only absolute paths and bare names are checked here. */
    const relativePath = !path.isAbsolute(command) && /[\\/]/.test(command);
    if (!relativePath && !findExecutable(command)) {
        const problem = `Cannot find the Magnesium interpreter "${command}".`;
        setServerState('stopped', problem);
        void showStartError(`${problem} Install Magnesium (mt install), or set magnesium.executablePath in the user settings to the magnesium executable.`);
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

export async function activate(context: vscode.ExtensionContext) {
    statusItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 0);
    context.subscriptions.push(statusItem);

    context.subscriptions.push(
        vscode.commands.registerCommand(RESTART_COMMAND, () => restartLanguageServer()),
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
