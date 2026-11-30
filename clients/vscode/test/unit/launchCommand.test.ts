import tape from 'tape'
import { LS_LAUNCH_CMD_PLACEHOLDER, resolveLaunchCommand } from '../../src/lib/launchCommand'

tape('default launch command uses the server path and args as-is', (assert) => {
  assert.deepEqual(
    resolveLaunchCommand(LS_LAUNCH_CMD_PLACEHOLDER, '/opt/slang-server', ['--log', 'info']),
    { command: '/opt/slang-server', args: ['--log', 'info'] }
  )
  assert.deepEqual(
    resolveLaunchCommand(
      `  ${LS_LAUNCH_CMD_PLACEHOLDER}  `,
      'C:\\Program Files\\slang-server.exe',
      []
    ),
    { command: 'C:\\Program Files\\slang-server.exe', args: [] }
  )
  assert.end()
})

tape('launch command can wrap the server in bash -c', (assert) => {
  assert.deepEqual(
    resolveLaunchCommand(
      "bash -c 'source setup.env ; ${LS_LAUNCH_CMD}'",
      '/opt/slang-server',
      ['--log', 'info']
    ),
    {
      command: 'bash',
      args: ['-c', 'source setup.env ; /opt/slang-server --log info'],
    }
  )
  assert.end()
})

tape('launch command can submit the server to bsub', (assert) => {
  assert.deepEqual(
    resolveLaunchCommand("bsub -I -q interactive '${LS_LAUNCH_CMD}'", '/opt/slang-server', []),
    {
      command: 'bsub',
      args: ['-I', '-q', 'interactive', '/opt/slang-server'],
    }
  )
  assert.end()
})

tape('launch command requires the placeholder', (assert) => {
  assert.throws(
    () => resolveLaunchCommand('slang-server', '/opt/slang-server', []),
    /must contain the \$\{LS_LAUNCH_CMD\} placeholder/
  )
  assert.end()
})
