import { parseArgsStringToArgv } from 'string-argv'

export const LS_LAUNCH_CMD_PLACEHOLDER = '${LS_LAUNCH_CMD}'

export function resolveLaunchCommand(
  launchCommand: string,
  serverPath: string,
  serverArgs: string[]
): { command: string; args: string[] } {
  if (!launchCommand.includes(LS_LAUNCH_CMD_PLACEHOLDER)) {
    throw new Error(
      `slang.launchCommand must contain the ${LS_LAUNCH_CMD_PLACEHOLDER} placeholder`
    )
  }

  if (launchCommand.trim() === LS_LAUNCH_CMD_PLACEHOLDER) {
    return { command: serverPath, args: serverArgs }
  }

  const inner = [serverPath, ...serverArgs].join(' ')
  const argv = parseArgsStringToArgv(
    launchCommand.split(LS_LAUNCH_CMD_PLACEHOLDER).join(inner)
  )
  if (argv[0] === undefined) {
    throw new Error('slang.launchCommand resolved to an empty command')
  }
  return { command: argv[0], args: argv.slice(1) }
}
