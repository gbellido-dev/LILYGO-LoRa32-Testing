const fs = require('node:fs');
const path = require('node:path');

const root = process.argv[2] || path.dirname(
  require.resolve('zigbee-herdsman/package.json', {paths: ['/app']}),
);
const version = JSON.parse(fs.readFileSync(path.join(root, 'package.json'), 'utf8')).version;
if (version !== '11.3.0') {
  throw new Error(`Unsupported zigbee-herdsman version: ${version}`);
}

const changes = [
  {
    file: 'uart.js',
    replacements: [
      ['waitFor(sequence, timeout = 2000) {', 'waitFor(sequence, timeout = 60000) {'],
      [
        'logger_1.logger.error(`Can\'t send DATA frame (${seq},${ackSeq},0): ${data.toString("hex")}`, NS);',
        'logger_1.logger.error(`Can\'t send DATA frame (${seq},${ackSeq},0)`, NS);',
      ],
    ],
  },
  {
    file: 'driver.js',
    replacements: [
      [
        'throw new Error(`Failure send ${commandId}:${JSON.stringify(frame)}`);',
        'throw new Error(`Failure send ${commandId}`);',
      ],
    ],
  },
];

const updated = changes.map(({file, replacements}) => {
  const filename = path.join(root, 'dist', 'adapter', 'zboss', file);
  let contents = fs.readFileSync(filename, 'utf8');
  for (const [before, after] of replacements) {
    if (contents.split(before).length !== 2) {
      throw new Error(`Expected exactly one match in ${filename}: ${before}`);
    }
    contents = contents.replace(before, after);
  }
  return {filename, contents};
});

for (const {filename, contents} of updated) {
  fs.writeFileSync(filename, contents);
}
console.log('Patched ZBOSS ACK timeout and sensitive error logging.');
