// SPDX-License-Identifier: GPL-3.0-or-later
// The documents themselves come from the repository (scripts/sync-docs.mjs).
export default {
  docs: [
    { type: 'category', label: 'Using Carryseed', collapsible: false, items: ['user-guide', 'packages', 'assistant', 'agents', 'app-development', 'tweak-development', 'device-tools', 'known-issues', 'mac-app'] },
    { type: 'category', label: 'Building & developing', items: ['build', 'development', 'building', 'abi-tests', 'performance'] },
    { type: 'category', label: 'How it works', collapsible: false, items: ['how-it-works', 'mac-architecture', 'layers', 'mac-gpu', 'metal-backend', 'architecture'] },
    { type: 'category', label: 'Project', items: ['contributing', 'trademarks'] },
  ],
};
