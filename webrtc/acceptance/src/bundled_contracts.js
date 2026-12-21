'use strict';

const path = require('node:path');
const { createContractValidator } = require('./contracts');

// Compile the shipped schemas once per Node worker. Validation is synchronous
// and validateContract copies each error before another caller can reuse Ajv.
module.exports = createContractValidator(path.join(__dirname, '..', 'schemas'));
