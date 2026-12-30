// SPDX-License-Identifier: MIT
import * as fs from 'fs'
import * as path from 'path'
import tape from 'tape'

// Compiled tests live in out/test/unit, so locate the extension root.
let extensionRoot = __dirname
while (
  !fs.existsSync(path.join(extensionRoot, 'languages', 'sv', 'systemverilog.configuration.json'))
) {
  const parent = path.dirname(extensionRoot)
  if (parent === extensionRoot) {
    throw new Error('SystemVerilog language configuration not found')
  }
  extensionRoot = parent
}
const config = JSON.parse(
  fs.readFileSync(
    path.join(extensionRoot, 'languages', 'sv', 'systemverilog.configuration.json'),
    'utf8'
  )
)

interface Region {
  indent: number
  endAbove: number
  line: number
}

// VS Code computes marker folds while scanning backwards. A line matching both
// the start and end markers counts as a start. Based on computeRanges() in
// microsoft/vscode src/vs/editor/contrib/folding/browser/indentRangeProvider.ts
// (MIT License).
function folds(text: string): number[][] {
  const lines = text.split(/\r\n|\r|\n/)
  const markers = config.folding.markers
  const pattern = new RegExp('(' + markers.start + ')|(?:' + markers.end + ')')
  const marker = -2
  const stack: Region[] = [{ indent: -1, endAbove: lines.length + 1, line: lines.length + 1 }]
  const result: number[][] = []

  for (let line = lines.length; line >= 1; line--) {
    const content = lines[line - 1]
    let indent = 0
    let i = 0
    for (; i < content.length; i++) {
      if (content[i] === ' ') {
        indent++
      } else if (content[i] === '\t') {
        indent = indent - (indent % 4) + 4
      } else {
        break
      }
    }
    if (i === content.length) {
      continue
    }

    const match = pattern.exec(content)
    if (match) {
      if (!match[1]) {
        stack.push({ indent: marker, endAbove: line, line })
        continue
      }
      let index = stack.length - 1
      while (index > 0 && stack[index].indent !== marker) {
        index--
      }
      if (index > 0) {
        stack.length = index + 1
        const end = stack[index]
        result.push([line, end.line])
        end.line = line
        end.indent = indent
        end.endAbove = line
        continue
      }
    }

    if (stack[stack.length - 1].indent > indent) {
      do {
        stack.pop()
      } while (stack[stack.length - 1].indent > indent)
      const endLine = stack[stack.length - 1].endAbove - 1
      if (endLine - line >= 1) {
        result.push([line, endLine])
      }
    }
    if (stack[stack.length - 1].indent === indent) {
      stack[stack.length - 1].endAbove = line
    } else {
      stack.push({ indent, endAbove: line, line })
    }
  }
  return result.sort((a, b) => a[0] - b[0] || b[1] - a[1])
}

function source(lines: string[], eol = '\n'): string {
  return lines.join(eol)
}

const reported = [
  'module demo;',
  '    `ifdef OUTER',
  '        `ifdef SELECT_A',
  '            localparam int A = 1;',
  '        `elsif SELECT_B',
  '            localparam int A = 2;',
  '        `endif',
  '',
  '        `ifdef SELECT_A',
  '            localparam int B = 1;',
  '        `elsif SELECT_B',
  '            localparam int B = 2;',
  '        `endif',
  '        localparam int AFTER = 0;',
  '    `endif',
  'endmodule',
]

tape('nested SystemVerilog conditionals with elsif fold to their matching endif', (t) => {
  const expected = [
    [1, 16],
    [2, 15],
    [3, 7],
    [9, 13],
  ]
  t.deepEqual(folds(source(reported.map((line) => line.trim()))), expected)
  for (const eol of ['\n', '\r\n']) {
    const actual = folds(source(reported, eol))
    for (const range of expected) {
      t.ok(
        actual.some((r) => r[0] === range[0] && r[1] === range[1]),
        'expected fold ' + range.join('-') + ' in ' + JSON.stringify(actual)
      )
    }
  }
  t.end()
})

tape('ifdef and ifndef fold through else and multiple elsif branches', (t) => {
  for (const opener of ['`ifdef X', '`ifndef X']) {
    t.deepEqual(folds(source(['module m;', opener, 'a;', '`else', 'b;', '`endif', 'endmodule'])), [
      [1, 7],
      [2, 6],
    ])
    t.deepEqual(
      folds(
        source([
          opener,
          'a;',
          '`elsif Y',
          'b;',
          '`elsif Z',
          'c;',
          '`else // fallback',
          'd;',
          '`endif',
        ])
      ),
      [[1, 9]]
    )
  }
  t.end()
})

tape('tab-indented conditionals inside regions remain foldable', (t) => {
  t.deepEqual(
    folds(
      source([
        '// #region outer',
        '\t`ifdef X',
        '\t    a;',
        '\t    b;',
        '\t`else',
        '\t    c;',
        '\t    d;',
        '\t`endif',
        '// #endregion',
      ])
    ),
    [
      [1, 9],
      [2, 8],
      [5, 7],
    ]
  )
  t.end()
})

tape('indented else branch retains its indentation fold', (t) => {
  t.deepEqual(
    folds(source(['`ifdef X', '    a;', '    b;', '`else', '    c;', '    d;', '`endif'])),
    [
      [1, 7],
      [4, 6],
    ]
  )
  t.end()
})

tape('conditionals without branches and declaration folds are unchanged', (t) => {
  t.deepEqual(
    folds(
      source([
        'package p;',
        '`ifndef X',
        'class c;',
        'function void f();',
        '`else_like',
        'endfunction',
        'endclass',
        '`endif',
        'endpackage',
      ])
    ),
    [
      [1, 9],
      [2, 8],
      [3, 7],
      [4, 6],
    ]
  )
  t.end()
})

tape('empty, adjacent and unmatched folding markers terminate', (t) => {
  t.deepEqual(folds(''), [])
  t.deepEqual(folds('   \n\t\n'), [])
  t.deepEqual(folds(source(['`ifdef X', '`endif'])), [[1, 2]])
  t.deepEqual(folds(source(['`endif', '`else', 'module m;', 'a;', 'endmodule'])), [[3, 5]])
  t.deepEqual(folds(source(['`ifdef X', 'a;', '`else', 'b;'])), [])
  t.deepEqual(folds(source(['endmodule', '`ifdef X', '`endif'])), [[2, 3]])
  t.end()
})
