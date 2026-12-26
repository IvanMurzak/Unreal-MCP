import { describeProjectServer } from './token-cases.js';

describeProjectServer([
  ['rql', ['rql', 'actors', '--no-start']],
  ['tools', ['tools', '--no-start']],
]);
