import { describeProjectServer } from './token-cases.js';

describeProjectServer([
  ['run-tool', ['run-tool', 'x', '--no-start']],
  ['run-system-tool', ['run-system-tool', 'x', '--no-start']],
]);
