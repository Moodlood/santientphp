import * as path from 'path';
import * as fs from 'fs';
import * as cp from 'child_process';
import * as vscode from 'vscode';
import {
    LanguageClient,
    LanguageClientOptions,
    ServerOptions,
    TransportKind
} from 'vscode-languageclient/node';

let client: LanguageClient | undefined;
let doctorChannel: vscode.OutputChannel | undefined;

function findCompilerBinary(): string {
    const config = vscode.workspace.getConfiguration('santientphp');
    const configuredPath = config.get<string>('compilerPath');

    if (configuredPath && configuredPath !== 'sphc' && configuredPath !== 'sphc.exe') {
        if (path.isAbsolute(configuredPath) && fs.existsSync(configuredPath)) {
            return configuredPath;
        }
        if (vscode.workspace.workspaceFolders && vscode.workspace.workspaceFolders.length > 0) {
            const root = vscode.workspace.workspaceFolders[0].uri.fsPath;
            const fullPath = path.resolve(root, configuredPath);
            if (fs.existsSync(fullPath)) {
                return fullPath;
            }
        }
    }

    // Check workspace build directories
    if (vscode.workspace.workspaceFolders && vscode.workspace.workspaceFolders.length > 0) {
        const root = vscode.workspace.workspaceFolders[0].uri.fsPath;
        const candidates = [
            path.join(root, 'build', 'bin', 'sphc.exe'),
            path.join(root, 'build', 'bin', 'sphc'),
            path.join(root, 'bin', 'sphc.exe'),
            path.join(root, 'bin', 'sphc')
        ];
        for (const cand of candidates) {
            if (fs.existsSync(cand)) {
                return cand;
            }
        }
    }

    return process.platform === 'win32' ? 'sphc.exe' : 'sphc';
}

function createClient(compilerPath: string): LanguageClient {
    const serverOptions: ServerOptions = {
        command: compilerPath,
        args: ['lsp'],
        transport: TransportKind.stdio
    };

    const clientOptions: LanguageClientOptions = {
        documentSelector: [{ scheme: 'file', language: 'santientphp' }],
        synchronize: {
            fileEvents: vscode.workspace.createFileSystemWatcher('**/*.sph')
        },
        outputChannelName: 'SantientPHP Language Server'
    };

    return new LanguageClient(
        'santientphp',
        'SantientPHP Language Server',
        serverOptions,
        clientOptions
    );
}

export async function activate(context: vscode.ExtensionContext) {
    const compilerPath = findCompilerBinary();

    // 1. Start Language Server Client
    try {
        client = createClient(compilerPath);
        await client.start();
    } catch (err) {
        vscode.window.showErrorMessage(
            `Failed to start SantientPHP Language Server with binary '${compilerPath}': ${err}`
        );
    }

    // 2. Command: Restart Server
    const restartCmd = vscode.commands.registerCommand('santientphp.restartServer', async () => {
        if (client) {
            try {
                await client.stop();
            } catch {
                // Ignore stop error
            }
        }
        const newBinary = findCompilerBinary();
        client = createClient(newBinary);
        try {
            await client.start();
            vscode.window.showInformationMessage('SantientPHP Language Server restarted successfully.');
        } catch (err) {
            vscode.window.showErrorMessage(`Failed to restart Language Server: ${err}`);
        }
    });

    // 3. Command: Doctor Diagnostics
    const doctorCmd = vscode.commands.registerCommand('santientphp.doctor', () => {
        if (!doctorChannel) {
            doctorChannel = vscode.window.createOutputChannel('SantientPHP Doctor');
        }
        doctorChannel.clear();
        doctorChannel.show(true);
        doctorChannel.appendLine('Running SantientPHP Doctor diagnostics...\n');

        const activeCompiler = findCompilerBinary();
        cp.exec(`"${activeCompiler}" doctor`, (error, stdout, stderr) => {
            if (stdout) {
                doctorChannel?.appendLine(stdout);
            }
            if (stderr) {
                doctorChannel?.appendLine(stderr);
            }
            if (error) {
                doctorChannel?.appendLine(`\nProcess exited with error code ${error.code}`);
            }
        });
    });

    // 4. Command: Build
    const buildCmd = vscode.commands.registerCommand('santientphp.build', () => {
        const editor = vscode.window.activeTextEditor;
        const activeCompiler = findCompilerBinary();
        const targetPath = editor && editor.document.fileName.endsWith('.sph')
            ? editor.document.fileName
            : '';

        const term = vscode.window.createTerminal('SantientPHP Build');
        term.show();
        const invokePrefix = process.platform === 'win32' ? '& ' : '';
        if (targetPath) {
            term.sendText(`${invokePrefix}"${activeCompiler}" build "${targetPath}"`);
        } else {
            term.sendText(`${invokePrefix}"${activeCompiler}" build`);
        }
    });

    // 5. Command: Run
    const runCmd = vscode.commands.registerCommand('santientphp.run', () => {
        const editor = vscode.window.activeTextEditor;
        if (!editor || !editor.document.fileName.endsWith('.sph')) {
            vscode.window.showWarningMessage('Please open a .sph file to run.');
            return;
        }
        const activeCompiler = findCompilerBinary();
        const term = vscode.window.createTerminal('SantientPHP Run');
        term.show();
        const invokePrefix = process.platform === 'win32' ? '& ' : '';
        term.sendText(`${invokePrefix}"${activeCompiler}" run "${editor.document.fileName}"`);
    });

    // 6. Command: Format (delegates to Language Server textDocument/formatting)
    const formatCmd = vscode.commands.registerCommand('santientphp.format', async () => {
        const editor = vscode.window.activeTextEditor;
        if (!editor || editor.document.languageId !== 'santientphp') return;
        await vscode.commands.executeCommand('editor.action.formatDocument');
    });

    const lintCmd = vscode.commands.registerCommand('santientphp.lint', () => {
        const editor = vscode.window.activeTextEditor;
        if (!editor || !editor.document.fileName.endsWith('.sph')) {
            vscode.window.showWarningMessage('Please open a .sph file to lint.');
            return;
        }
        const activeCompiler = findCompilerBinary();
        const term = vscode.window.createTerminal('SantientPHP Lint');
        term.show();
        const invokePrefix = process.platform === 'win32' ? '& ' : '';
        term.sendText(`${invokePrefix}"${activeCompiler}" lint "${editor.document.fileName}"`);
    });

    const profileCmd = vscode.commands.registerCommand('santientphp.profile', () => {
        const editor = vscode.window.activeTextEditor;
        if (!editor || !editor.document.fileName.endsWith('.sph')) {
            vscode.window.showWarningMessage('Please open a .sph file to profile.');
            return;
        }
        const activeCompiler = findCompilerBinary();
        const term = vscode.window.createTerminal('SantientPHP Profile');
        term.show();
        const invokePrefix = process.platform === 'win32' ? '& ' : '';
        term.sendText(`${invokePrefix}"${activeCompiler}" profile --profile-time --profile-mem "${editor.document.fileName}"`);
    });

    const debugConfigProvider = vscode.debug.registerDebugConfigurationProvider('santientphp', {
        resolveDebugConfiguration(
            _folder: vscode.WorkspaceFolder | undefined,
            config: vscode.DebugConfiguration
        ): vscode.ProviderResult<vscode.DebugConfiguration> {
            if (!config.type && !config.request && !config.name) {
                const editor = vscode.window.activeTextEditor;
                if (editor && editor.document.languageId === 'santientphp') {
                    config.type = 'santientphp';
                    config.name = 'Debug Active SantientPHP File';
                    config.request = 'launch';
                    config.program = '${file}';
                    config.stopOnEntry = false;
                }
            }
            if (!config.compilerPath) {
                config.compilerPath = findCompilerBinary();
            }
            return config;
        }
    });

    const debugFactory = vscode.debug.registerDebugAdapterDescriptorFactory('santientphp', {
        createDebugAdapterDescriptor(): vscode.ProviderResult<vscode.DebugAdapterDescriptor> {
            return new vscode.DebugAdapterExecutable(findCompilerBinary(), ['dap']);
        }
    });

    context.subscriptions.push(
        restartCmd,
        doctorCmd,
        buildCmd,
        runCmd,
        formatCmd,
        lintCmd,
        profileCmd,
        debugConfigProvider,
        debugFactory
    );
}

export async function deactivate(): Promise<void> {
    if (client) {
        await client.stop();
    }
}

