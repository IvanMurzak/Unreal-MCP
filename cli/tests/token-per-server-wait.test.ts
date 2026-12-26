import { describeProjectServer } from './token-cases.js';

describeProjectServer([
  ['wait-for-ready', ['wait-for-ready', '--timeout', '600', '--interval', '200']],
]);
