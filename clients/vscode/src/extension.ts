// SPDX-License-Identifier: MIT
import * as vscode from 'vscode'

import path from 'path'
import * as semver from 'semver'
import * as fs from 'fs'

import * as vscodelc from 'vscode-languageclient/node'
import { LanguageClient, LanguageClientOptions, ServerOptions } from 'vscode-languageclient/node'
import {
  ExternalFormatter,
  DeprecatedExternalFormatter,
  ExternalFormatterConfig,
  ValidatedFormatterConfig,
} from './ExternalFormatter'
import { DEFAULT_FORMATTER_TIMEOUT_MS } from './lib/formatProcess'
import {
  ActivityBarComponent,
  CommandNode,
  ConfigObject,
  EditorButton,
  ViewContainerSpec,
} from './lib/libconfig'
import { PathConfigObject } from './lib/pathConfig'
import { ProjectComponent } from './sidebar/ProjectComponent'
import * as slang from './SlangInterface'
import {
  AnyVerilogLanguages,
  anyVerilogSelector,
  getWorkspaceFolder,
  HDLFiles,
  toPosix,
} from './utils'
import { glob } from 'glob'
import { SlangClientInfoFeature } from './lib/clientInfo'
import { InactiveRegionsFeature } from './lib/inactiveRegions'
import { DebugScanFeature, debugScanCommand } from './lib/debugScan'
import { LS_LAUNCH_CMD_PLACEHOLDER, resolveLaunchCommand } from './lib/launchCommand'

export var ext: SlangExtension

interface QuickPickItem extends vscode.QuickPickItem {
  value: unknown
}

interface QuickPickAction {
  onSelectCommand: string
  interactionSource?: slang.InteractionSource
}

interface QuickPickParams extends QuickPickAction {
  placeholder: string
  items: QuickPickItem[]
}

export class SlangExtension extends ActivityBarComponent {
  ////////////////////////////////////////////////
  /// top level configs
  ////////////////////////////////////////////////

  formatDirs: ConfigObject<string[]> = new ConfigObject({
    default: [],
    description: 'Directories to format',
    deprecationMessage: 'Use `slang.formatters` instead.',
  })

  formatters: ConfigObject<Array<ExternalFormatterConfig>> = new ConfigObject({
    default: [],
    description:
      'List of formatter configurations. \
Each entry specifies a command, directories to format, and language IDs. \
File input is sent to stdin, and formatted output is read from stdout.',
    items: {
      type: 'object',
      properties: {
        command: {
          type: 'string',
          description:
            'Formatter command (file contents sent to stdin, formatted output from stdout)',
        },
        dirs: {
          type: 'array',
          items: { type: 'string' },
          description:
            'Directories to format. Relative to workspace root, and must not overlap. Formats all if omitted.',
        },
        languageIds: {
          type: 'array',
          items: { type: 'string', enum: AnyVerilogLanguages },
          default: HDLFiles,
          description: 'Language IDs to format (e.g., "systemverilog", "verilog")',
        },
        timeout: {
          type: 'number',
          default: DEFAULT_FORMATTER_TIMEOUT_MS,
          minimum: 0,
          description:
            'Milliseconds to wait for the formatter before stopping it. 0 disables the time limit.',
        },
      },
    },
  })

  ////////////////////////////////////////////////
  /// extension subcomponents
  ////////////////////////////////////////////////

  // Legacy formatter instances (deprecated, use formatters config instead)
  svFormat: DeprecatedExternalFormatter = new DeprecatedExternalFormatter()
  verilogFormat: DeprecatedExternalFormatter = new DeprecatedExternalFormatter()

  private activeFormatters: ExternalFormatter[] = []

  // Inactive preprocessor region highlighting
  inactiveRegions: InactiveRegionsFeature = new InactiveRegionsFeature()

  // Side bar
  project: ProjectComponent = new ProjectComponent()

  ////////////////////////////////////////////////
  /// top level commands and configs
  ////////////////////////////////////////////////
  expandDir: vscode.Uri | undefined = undefined

  private async executeQuickPickAction(params: QuickPickAction, value: unknown): Promise<void> {
    if (params.interactionSource !== undefined && typeof value === 'string') {
      await this.project.setInstance.func(value, params.interactionSource)
      return
    }

    await vscode.commands.executeCommand(params.onSelectCommand, value)
  }

  quickPick: CommandNode = new CommandNode(
    {
      title: 'Quick Pick',
    },
    async (params: QuickPickParams) => {
      const picked = await vscode.window.showQuickPick(params.items, {
        placeHolder: params.placeholder,
      })
      if (!picked) {
        return
      }

      await this.executeQuickPickAction(params, picked.value)
    }
  )

  showInHierarchy: CommandNode = new CommandNode(
    {
      title: 'Show in Hierarchy',
    },
    async (params: slang.ActivateInstanceParams) => {
      await this.project.showInHierarchy(params)
    }
  )

  rewrite: EditorButton = new EditorButton(
    {
      title: 'Expand Macros',
      shortTitle: 'Expand macros',
      languages: ['verilog', 'systemverilog'],
      icon: '$(open-preview)',
    },
    async () => {
      let doc = vscode.window.activeTextEditor?.document
      if (doc === undefined) {
        vscode.window.showErrorMessage('Open a verilog document to expand macros')
        return
      }
      if (this.expandDir === undefined) {
        return
      }

      let expUri: vscode.Uri = vscode.Uri.joinPath(this.expandDir, doc.uri.path.split('/').pop()!)
      const ok = await slang.expandMacros({ src: doc.uri.fsPath, dst: expUri.fsPath })
      if (!ok) {
        await vscode.window.showErrorMessage('Failed to expand macros')
        return
      }
      await vscode.workspace.openTextDocument(expUri)
      await vscode.commands.executeCommand('vscode.diff', expUri, doc.uri)
    }
  )

  client: LanguageClient | undefined
  private readonly debugScanFeature = new DebugScanFeature((available) => {
    void vscode.commands.executeCommand('setContext', 'slang.debugScanAvailable', available)
  })

  debugScanDocument: CommandNode = new CommandNode(
    {
      title: 'Debug: Scan Current Document',
      paletteWhen: 'slang.debugScanAvailable',
      enablement:
        'slang.debugScanAvailable && editorLangId =~ /^(verilog|systemverilog)(header)?$/',
    },
    async () => {
      const document = vscode.window.activeTextEditor?.document
      const client = this.client
      if (!document || !AnyVerilogLanguages.includes(document.languageId)) {
        await vscode.window.showInformationMessage(
          'Open a Verilog or SystemVerilog document to scan'
        )
        return
      }
      if (!client || !this.debugScanFeature.available) {
        await vscode.window.showErrorMessage(
          'The connected slang-server does not support debug scans'
        )
        return
      }
      try {
        const result = await vscode.window.withProgress(
          {
            location: vscode.ProgressLocation.Notification,
            title: 'Scanning hovers, definitions, and completions',
            cancellable: true,
          },
          (_progress, token) =>
            client.sendRequest<{ diagnostics: vscodelc.Diagnostic[] }>(
              vscodelc.ExecuteCommandRequest.type.method,
              { command: debugScanCommand, arguments: [{ uri: document.uri.toString() }] },
              token
            )
        )
        if (result.diagnostics.length > 0) {
          await vscode.commands.executeCommand('workbench.actions.view.problems')
        }
        vscode.window.setStatusBarMessage(
          `slang: Scan found ${result.diagnostics.length} issues`,
          5000
        )
        return result
      } catch (error) {
        if (
          error instanceof vscodelc.ResponseError &&
          error.code === vscodelc.LSPErrorCodes.RequestCancelled
        ) {
          return
        }
        await vscode.window.showErrorMessage(`Document scan failed: ${String(error)}`)
        return undefined
      }
    }
  )

  private isRestarting: boolean = false
  private readonly serverOutputChannel: vscode.OutputChannel

  path: PathConfigObject = new PathConfigObject(
    {
      description:
        'Path to slang-server (not slang). Run "slang: Restart Language Server" to apply changes.',
    },
    {
      windows: 'slang-server.exe',
      linux: 'slang-server',
      mac: 'slang-server',
    },
    {
      envVar: 'SLANG_SERVER_PATH',
      installer: {
        githubRepo: 'hudson-trading/slang-server',
        assetNames: {
          windows: 'slang-server-windows-x64.zip',
          linux: 'slang-server-linux-x64.tar.gz',
          mac: 'slang-server-macos.tar.gz',
        },
      },
    }
  )

  args: ConfigObject<string[]> = new ConfigObject({
    default: [],
    description:
      'Arguments to pass to the slang-server. These are different from slang flags; for those open `.slang/server.json`. Run "slang: Restart Language Server" to apply changes.',
  })

  debugArgs: ConfigObject<string[]> = new ConfigObject({
    default: [],
    description:
      'Arguments to pass to slang-server when debugging. Run "slang: Restart Language Server" to apply changes.',
  })

  launchCommand: ConfigObject<string> = new ConfigObject({
    default: LS_LAUNCH_CMD_PLACEHOLDER,
    description:
      'Command used to start the language server. Must contain the ${LS_LAUNCH_CMD} placeholder, which is replaced with the resolved slang.path plus slang.args (or slang.debugArgs when debugging). Use this to wrap the server in a setup script or submit it to a cluster (for example bsub). Run "slang: Restart Language Server" to apply changes.',
    markdownDescription:
      'Command used to start the language server.\n\n' +
      '**Note:** The command must contain the `${LS_LAUNCH_CMD}` placeholder. It is replaced with the full command that starts slang-server for the resolved `slang.path` and `slang.args` (or `slang.debugArgs` when debugging).\n\n' +
      '**Examples:**\n\n' +
      '- Submit the language server command to bsub:\n\n' +
      '  `bsub -I ... \'${LS_LAUNCH_CMD}\'`\n\n' +
      '- Run a command before starting the language server:\n\n' +
      '  `bash -c \'source setup.env ; ${LS_LAUNCH_CMD}\'`\n\n' +
      'Default: `${LS_LAUNCH_CMD}`\n\n' +
      'Run "slang: Restart Language Server" to apply changes.',
  })

  /// The final config from slang-server json files
  slangConfig: slang.Config = {}

  async setupLanguageClient(): Promise<void> {
    this.debugScanFeature.clear()
    const slangServerPath = await this.path.resolveToolPath(this.context, this.logger)
    if (!slangServerPath) {
      return
    }
    this.logger.info('Starting language server')

    let runLaunch
    let debugLaunch
    try {
      const launchCommand = this.launchCommand.getValue()
      runLaunch = resolveLaunchCommand(launchCommand, slangServerPath, this.args.getValue())
      debugLaunch = resolveLaunchCommand(launchCommand, slangServerPath, this.debugArgs.getValue())
    } catch (error) {
      const message = error instanceof Error ? error.message : String(error)
      this.logger.error(message)
      await vscode.window.showErrorMessage(message)
      return
    }

    // this.logger.info(`Launching language server: ${runLaunch.command} ${runLaunch.args.join(' ')}`)
    const serverOptions: ServerOptions = {
      run: runLaunch,
      debug: debugLaunch,
    }

    const clientOptions: LanguageClientOptions = {
      documentSelector: anyVerilogSelector,
      outputChannel: this.serverOutputChannel,
    }

    this.client = new LanguageClient('slang-server', serverOptions, clientOptions)
    this.client.info(`Starting language server: ${slangServerPath}`)
    const clientInfo = {
      name: this.context.extension.packageJSON.name as string,
      version: this.context.extension.packageJSON.version as string,
    }

    this.client.registerFeature(new SlangClientInfoFeature(clientInfo))
    this.client.registerFeature(this.debugScanFeature)
    this.context.subscriptions.push(
      this.client.onNotification(
        'slang/activeInstanceChanged',
        (params: slang.ActivateInstanceParams) => {
          void this.project.onActiveInstanceChanged(params)
        }
      )
    )

    this.client.registerFeature(this.inactiveRegions)
    this.inactiveRegions.register(this.client)

    this.context.subscriptions.push(
      this.client.onDidChangeState(
        ({ oldState, newState }: { oldState: vscodelc.State; newState: vscodelc.State }) => {
          if (newState === vscodelc.State.Running) {
            // clangd starts or restarts after crash.
            this.client!.onNotification('slang/setConfig', (config: slang.Config) => {
              // Set after initialization
              this.slangConfig = config
            })
          } else if (
            oldState === vscodelc.State.Running &&
            newState === vscodelc.State.Stopped &&
            !this.isRestarting
          ) {
            vscode.window
              .showErrorMessage(
                'Slang language server has crashed. You can restart it using the "Restart Language Server" command.',
                'Restart Now'
              )
              .then((selection) => {
                if (selection === 'Restart Now') {
                  this.restartLanguageServer.func()
                }
              })
          }
        }
      )
    )

    await this.client.start()
    this.logger.info('Language server started')
    await this.project.onStart()

    // Log and check version compatibility
    const clientVersion = clientInfo.version
    this.logger.info(`Using ${clientInfo.name} v${clientVersion}`)

    const serverInfo = this.client.initializeResult?.serverInfo
    const serverFullVersion = serverInfo?.version?.trim()

    if (!serverInfo || !serverFullVersion) {
      this.logger.warn('Using old version of slang server without version info.')
      await this.offerServerUpdate(
        'You are using an old version of slang-server without version information.'
      )
      return
    }

    this.logger.info(`Using ${serverInfo.name} v${serverFullVersion}`)
    // Extract semver part (before '+' git hash): "1.2.3+hash" -> "1.2.3"
    const serverVersion = serverFullVersion.split('+')[0] ?? null

    if (clientVersion) {
      const parsedServer = semver.coerce(serverVersion)
      const parsedClient = semver.coerce(clientVersion)

      if (!parsedServer || !parsedClient) {
        this.logger.warn(
          `Failed to parse versions: server=${serverVersion}, client=${clientVersion}`
        )
      } else {
        // Server must have at least client's major.minor version
        const minRequiredVersion = `${parsedClient.major}.${parsedClient.minor}.0`
        const serverMajorMinor = `${parsedServer.major}.${parsedServer.minor}.0`

        if (semver.lt(serverMajorMinor, minRequiredVersion)) {
          await this.offerServerUpdate(
            `Slang server v${serverVersion} is older than minimum required v${minRequiredVersion} for design-aware features.`
          )
          return
        }
      }
    }

    // Check for updates in the background (only for managed installs)
    if (this.path.managedInstall) {
      void this.checkForUpdates(serverVersion)
    }
  }

  private async offerServerUpdate(message: string): Promise<void> {
    if (this.path.hasConfiguredPath()) {
      const openSetting = 'Open slang.path Setting'
      const promptMessage =
        `${message} Please update your server installation, or clear \`slang.path\` ` +
        'to switch to a managed install.'
      this.logger.warn(
        `${promptMessage} Select "${openSetting}" in the notification, or search Settings for @id:slang.path.`
      )
      const response = await vscode.window.showWarningMessage(promptMessage, openSetting)
      if (response === openSetting) {
        await vscode.commands.executeCommand('workbench.action.openSettings', '@id:slang.path')
      }
      return
    }

    const install = this.path.managedInstall ? 'Update Managed Server' : 'Switch to Managed Install'
    const promptMessage = this.path.managedInstall
      ? `${message} Please update your managed server installation.`
      : `${message} Please update your server installation, or switch to a managed install.`
    this.logger.warn(
      `${promptMessage} Select "${install}" in the notification, or restart the language server to show it again.`
    )
    const response = await vscode.window.showWarningMessage(promptMessage, install)
    if (response !== install) {
      return
    }

    const binaryPath = await this.path.installManaged(this.context, this.logger)
    if (binaryPath !== undefined) {
      await this.restartLanguageServer.func()
    }
  }

  private async checkForUpdates(installedVersion: string | null): Promise<void> {
    const updated = await this.path.maybeInstallUpdate(this.context, this.logger, installedVersion)
    if (!updated) {
      return
    }

    const restart = 'Restart Now'
    const message = 'slang-server has been updated. Restart the language server to use it.'
    this.logger.info(
      `${message} Select "${restart}" in the notification, or run "slang: Restart Language Server".`
    )
    const resp = await vscode.window.showInformationMessage(message, restart)
    if (resp === restart) {
      await this.restartLanguageServer.func()
    }
  }

  restartLanguageServer: CommandNode = new CommandNode(
    {
      title: 'Restart Language Server',
    },
    async () => {
      this.isRestarting = true
      this.logger.info('Restarting language server by explicit request')
      this.client?.info('Restarting language server by explicit request')
      try {
        await this.stopServer()
        await this.setupLanguageClient()
        // This needs to be after to ensure that the server is up
        await this.project.clearTopLevel.func()
        await this.showOutput.func()
      } finally {
        this.isRestarting = false
      }
    }
  )

  showOutput: CommandNode = new CommandNode(
    {
      title: 'Show Output',
    },
    async () => {
      this.serverOutputChannel.show()
    }
  )

  async stopServer() {
    this.debugScanFeature.clear()
    if (this.client !== undefined) {
      this.logger.info('Stopping language server')
      this.client.info('Stopping language server')
      try {
        await this.client.stop()
      } catch (e) {
        this.logger.warn('Stopping server failed: ' + e)
      }
      this.client = undefined
    }
  }

  context: vscode.ExtensionContext

  constructor(context: vscode.ExtensionContext, obj: ViewContainerSpec) {
    super(obj)
    this.context = context
    this.serverOutputChannel = vscode.window.createOutputChannel('slang-server')
    context.subscriptions.push(this.serverOutputChannel)
  }

  async activate(context: vscode.ExtensionContext) {
    await this.setupLanguageClient()

    if (context.storageUri !== undefined) {
      this.expandDir = vscode.Uri.joinPath(context.storageUri, 'expanded')
      // Have to create if it doesn't exists, including storage uri
      fs.mkdirSync(this.expandDir.fsPath, { recursive: true })
    }

    /////////////////////////////////////////////
    // Configure Format on save
    /////////////////////////////////////////////

    context.subscriptions.push(
      this.onConfigUpdated(() => {
        void this.checkFormatDirs()
      })
    )
    await this.checkFormatDirs()

    this.logger.info(`${context.extension.id} activation finished.`)
  }

  private async checkFormatDirs() {
    // Dispose all existing formatters
    for (const formatter of this.activeFormatters) {
      formatter.dispose()
    }
    this.activeFormatters = []

    const configs = this.formatters.getValue()
    for (let i = 0; i < configs.length; i++) {
      const config = configs[i]
      if (config.command === undefined) {
        await vscode.window.showErrorMessage(
          `Formatter at index ${i} is missing "command" field. Skipping.`
        )
        continue
      }

      const formatter = new ExternalFormatter(config as ValidatedFormatterConfig, this.logger)
      this.activeFormatters.push(formatter)
    }
    if (configs.length === 0) {
      // Legacy support
      const svCommand = this.svFormat.command.getValue()
      if (svCommand.length > 0) {
        const svFormatter = new ExternalFormatter(
          {
            command: svCommand,
            dirs: this.formatDirs.getValue(),
            languageIds: ['systemverilog'],
          },
          this.logger
        )
        this.activeFormatters.push(svFormatter)
      }

      const verilogCommand = this.verilogFormat.command.getValue()
      if (verilogCommand.length > 0) {
        const verilogFormatter = new ExternalFormatter(
          {
            command: verilogCommand,
            dirs: this.formatDirs.getValue(),
            languageIds: ['verilog'],
          },
          this.logger
        )
        this.activeFormatters.push(verilogFormatter)
      }
    }

    this.logger.info(`Registered ${this.activeFormatters.length} external formatter(s).`)
  }

  public async findFiles(globs: string[]): Promise<vscode.Uri[]> {
    let ws = getWorkspaceFolder()
    if (ws === undefined) {
      return []
    }

    const find = async (str: string): Promise<vscode.Uri[]> => {
      const normalized = toPosix(str)
      let ret: vscode.Uri[]
      if (path.isAbsolute(normalized)) {
        ret = (await glob(normalized, { dot: true })).map((p: string) => vscode.Uri.file(p))
      } else {
        ret = (await glob(toPosix(path.join(ws, str)), { dot: true })).map((p: string) =>
          vscode.Uri.file(p)
        )
      }
      return ret
    }
    let uriList: vscode.Uri[][] = await Promise.all(globs.map(find))
    let uris = uriList.reduce((acc, curr) => acc.concat(curr), [])
    return uris
  }
}

export async function deactivate(): Promise<void> {
  await ext.stopServer()
  ext.logger.info('Deactivated')
}

export async function activate(context: vscode.ExtensionContext) {
  ext = new SlangExtension(context, {
    id: 'slang',
    title: 'slang',
    icon: '$(chip)',
  })
  await ext.activateExtension('slang', 'slang', context, [
    'AndrewNolte.vscode-system-verilog',
    'AndrewNolte.vscode-slang',
    'mshr-h.veriloghdl',
    'eirikpre.systemverilog',
    'IMCTradingBV.svlangserver',
  ])
  return ext
}
