// SPDX-License-Identifier: GPL-3.0-or-later
// Copies the repository's Markdown documents into site/docs/ for Docusaurus, so the files under
// docs/ (and a few at the top) stay the one source: GitHub shows them as they are, and the
// website is built from the same text. Links between published documents become site links;
// links to anything else go to the file on GitHub. site/docs/ is generated: do not edit it.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const site = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const repo = path.dirname(site);
const out = path.join(site, 'docs');
const github = 'https://github.com/everettjf/carryseed';

// Repository file -> document id (its URL under /docs/), sidebar label and order, and what the
// page is about in a sentence.
export const pages = [
  { src: 'docs/user-guide.md', id: 'user-guide', label: 'User guide', slug: '/', about: 'Install Carryseed, make a device, and use it: models, windows, apps, files, the clipboard, and what the first start downloads.' },
  { src: 'docs/packages.md', id: 'packages', label: 'Packages & tweaks (Irisin)', about: 'Irisin and Sileo on Carryseed: rootless and RootHide packages, sources, and tweaks only in the apps you choose.' },
  { src: 'docs/assistant.md', id: 'assistant', label: 'Assistant (beta)', about: 'Say or type what to do on a device, and OpenAI\'s models do it there with your ChatGPT account: setup, voice, what is sent, and the limits.' },
  { src: 'docs/agents.md', id: 'agents', label: 'Agents (MCP)', about: 'Let an AI agent on your Mac (Claude Code, Codex, Cursor) see and operate a device: the settings, the carryseed command, the MCP server and the skill.' },
  { src: 'docs/app-development.md', id: 'app-development', label: 'Developing apps', about: 'Build your Xcode project, install and open the app on a device in Carryseed with one command, read its log, and find the line that crashed.' },
  { src: 'docs/tweak-development.md', id: 'tweak-development', label: 'Developing tweaks', about: 'Develop tweaks on a device in Carryseed: build on the Mac, install in seconds, check that the tweak loaded, read logs and crash reports.' },
  { src: 'docs/device-tools.md', id: 'device-tools', label: 'Tools on the device', about: 'Developer tools that run on the device itself in Carryseed: an IDE, a terminal over SSH, a process inspector, a file manager, a crash viewer.' },
  { src: 'KNOWN-ISSUES.md', id: 'known-issues', label: 'Known issues', about: 'What does not work yet in Carryseed, what each Mac and model needs, and what was fixed in which version.' },
  { src: 'tools/mac-panel/README.md', id: 'mac-app', label: 'The Mac app', about: 'The Mac app: its Linux VM, devices and their disks, settings, and the device control service the carryseed command talks to.' },
  { src: 'docs/vm.md', id: 'build', label: 'Build Carryseed', about: 'Build Carryseed yourself on an Apple Silicon Mac: the Linux VM, the kernel stand-in, the app, and packaging.' },
  { src: 'docs/development.md', id: 'development', label: 'Development & debugging', about: "Developing Carryseed: ikernel's flags and logs, running programs and tests on a device, and debugging guest processes." },
  { src: 'docs/building.md', id: 'building', label: 'Firmware files & fwprep', about: "Where Carryseed's scripts look for firmware on a development Mac, and what fwprep does with it." },
  { src: 'docs/performance.md', id: 'performance', label: 'Measuring performance', about: "How Carryseed's speed is measured: a device's idle CPU, its start time, and a benchmark of kernel calls beside the Mac's own XNU." },
  { src: 'tests/abi/README.md', id: 'abi-tests', label: 'ABI tests', about: "The ABI tests: programs run on both a Mac's XNU and Carryseed's kernel, whose records must agree, and how to add one." },
  { src: 'docs/how-it-works.md', id: 'how-it-works', label: 'How it works', about: "How Carryseed runs Apple's unmodified iOS on a Mac without CPU emulation: a Linux VM, a stand-in for XNU, and the Mac's GPU through Metal." },
  { src: 'docs/mac-architecture.md', id: 'mac-architecture', label: 'Architecture on the Mac', about: 'The pieces of Carryseed on the Mac and how they connect: the app, the VM, the kernel stand-in, display, input and sound.' },
  { src: 'docs/layers.md', id: 'layers', label: 'Layers and iDroid backports', about: 'How Carryseed divides responsibilities across five layers and reviews individual upstream changes each week.' },
  { src: 'docs/architecture.md', id: 'architecture', label: 'ikernel internals (iDroid)', about: "ikernel's internals, from iDroid: traps, BSD calls, Mach IPC, VM, IOKit and the shared kernel state." },
  { src: 'docs/mac-gpu.md', id: 'mac-gpu', label: 'The Mac GPU path', about: "How iOS's Metal reaches the Mac's GPU in Carryseed." },
  { src: 'docs/metal-backend-plan.md', id: 'metal-backend', label: 'The Metal backend', about: "The plan, now done, for the Metal backend that drives the Mac's GPU directly (0.3)." },
  { src: 'CONTRIBUTING.md', id: 'contributing', label: 'Contributing', about: "Contributing to Carryseed: the license, sign-off, and the clean-room rule for anything of Apple's." },
  { src: 'TRADEMARKS.md', id: 'trademarks', label: 'Trademarks', about: "Use of the iDroid name and picture, and of Apple's trademarks." },
];

const byPath = new Map(pages.map((p) => [p.src, p]));

function rewrite(target, from) {
  if (/^([a-z]+:|#|\/)/i.test(target)) return target;
  const [file, frag] = target.split('#');
  const rel = path.posix.normalize(path.posix.join(path.posix.dirname(from), file));
  if (rel.startsWith('site/static/')) return '/' + rel.slice('site/static/'.length);
  const page = byPath.get(rel);
  if (page) return `/docs/${page.slug === '/' ? '' : page.id}${frag ? '#' + frag : ''}`;
  const kind = fs.existsSync(path.join(repo, rel)) && fs.statSync(path.join(repo, rel)).isDirectory() ? 'tree' : 'blob';
  return `${github}/${kind}/main/${rel}${frag ? '#' + frag : ''}`;
}

function convert(page) {
  let text = fs.readFileSync(path.join(repo, page.src), 'utf8');
  text = text.replace(/^<!--\s*SPDX-License-Identifier:[^>]*-->\n/, '');
  // Links outside fenced code: [text](target) and ![alt](target).
  const parts = text.split(/(^```[\s\S]*?^```)/m);
  for (let i = 0; i < parts.length; i += 2) {
    parts[i] = parts[i].replace(/(!?\[[^\]]*\]\()([^)\s]+)(\))/g, (m, a, t, b) => a + rewrite(t, page.src) + b);
  }
  text = parts.join('');
  const front = ['---', `id: ${page.id}`, `sidebar_label: ${JSON.stringify(page.label)}`];
  if (page.slug) front.push(`slug: ${page.slug}`);
  // The page's description: search results, link previews and llms.txt (plugins/llms.mjs).
  if (page.about) front.push(`description: ${JSON.stringify(page.about)}`);
  front.push(`custom_edit_url: ${github}/edit/main/${page.src}`, '---', '');
  return front.join('\n') + text;
}

fs.rmSync(out, { recursive: true, force: true });
fs.mkdirSync(out, { recursive: true });
for (const page of pages) fs.writeFileSync(path.join(out, `${page.id}.md`), convert(page));
// The skills (skills/NAME/SKILL.md), for agents to fetch: /skills/NAME/SKILL.md on the site.
const skills = path.join(site, 'static', 'skills');
fs.rmSync(skills, { recursive: true, force: true });
fs.cpSync(path.join(repo, 'skills'), skills, { recursive: true });
console.log(`sync-docs: ${pages.length} documents into ${path.relative(repo, out)}/`);
