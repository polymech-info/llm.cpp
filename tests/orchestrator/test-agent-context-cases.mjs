#!/usr/bin/env node
/**
 * Desktop loopback check for packages/llm.cpp/docs/Tanit-Context-Cases.json.
 *
 * Each case plants the home session under PM_IMAGE_SESSION_DIR and, when the
 * case names other chats, plants those turn_pairs where query_store reads them.
 * The planner is enabled and the loopback router records its prompt without
 * an HTTP call. The executor answer is the scripted "ok".
 */
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

import { llmExe } from './exe.mjs';
import {
  bootstrapAgentHarness,
  createAgentHarnessOptions,
  runAgentRound,
} from './test-agent-commons.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const casesPath = join(here, '..', '..', 'docs', 'Tanit-Context-Cases.json');
const doc = JSON.parse(readFileSync(casesPath, 'utf8'));
const only = new Set(
  process.argv.filter((arg) => arg.startsWith('--only=')).flatMap((arg) => arg.slice('--only='.length).split(',')),
);

function textOf(content) {
  if (typeof content === 'string') return content;
  if (Array.isArray(content)) {
    return content.map((part) => {
      if (typeof part === 'string') return part;
      if (part && typeof part.text === 'string') return part.text;
      return '';
    }).join('\n');
  }
  return content == null ? '' : JSON.stringify(content);
}

function dialogueFrom(result) {
  const messages = result?.transcript?.messages;
  if (!Array.isArray(messages)) return [];
  const spoken = messages
    .filter((message) => message && (message.role === 'user' || message.role === 'assistant'))
    .map((message) => ({ role: message.role, content: textOf(message.content) }));
  const last = spoken[spoken.length - 1];
  if (last?.role === 'assistant' && last.content === 'ok') spoken.pop();
  return spoken;
}

function plannerText(result) {
  const messages = result?.planner?.messages || result?.transcript?.planner?.messages;
  if (!Array.isArray(messages)) return '';
  return messages.map((message) => textOf(message?.content)).join('\n');
}

function executorText(result) {
  const messages = result?.transcript?.messages;
  if (!Array.isArray(messages)) return '';
  return messages.map((message) => textOf(message?.content)).join('\n');
}

function plantSessions(sessionDir, spec) {
  const turn = spec.turn;
  const memory = structuredClone(turn.memory_state || { items: {} });
  const marks = spec.source_annotations || {};
  const items = memory.items && typeof memory.items === 'object' ? memory.items : {};
  for (const [id, note] of Object.entries(marks)) {
    if (note !== 'verified_legacy_delegated_goal_without_transcript' || !items[id]) continue;
    items[id].metadata = { ...(items[id].metadata || {}), delegated_goal_only: true };
    items[id].id = items[id].id || id;
  }
  mkdirSync(sessionDir, { recursive: true });
  writeFileSync(join(sessionDir, 'fixture-home.json'), JSON.stringify({
    id: 'fixture-home',
    title: spec.id,
    created_at: '2026-12-18T15:00:00Z',
    updated_at: '2026-12-18T15:00:01Z',
    memory_state: memory,
    events: turn.recent_events || [],
  }, null, 2));

  const foreign = spec.query_store?.memoryItems || [];
  if (foreign.length === 0) return;
  const bySession = new Map();
  for (const row of foreign) {
    const sid = row.sessionId || 'fixture-away';
    if (!bySession.has(sid)) bySession.set(sid, {});
    const id = row.id || `item-${bySession.get(sid).length}`;
    bySession.get(sid)[id] = { ...row, id };
  }
  const chatWeb = join(sessionDir, 'chat-web');
  mkdirSync(chatWeb, { recursive: true });
  for (const [sid, rows] of bySession) {
    writeFileSync(join(chatWeb, `${sid}.json`), JSON.stringify({
      id: sid,
      title: sid,
      created_at: '2026-12-18T14:00:00Z',
      updated_at: '2026-12-18T14:00:01Z',
      memory_state: { items: rows },
      events: [],
    }, null, 2));
  }
}

function sameDialogue(actual, expected) {
  if (actual.length !== expected.length) return false;
  return actual.every((message, index) =>
    message.role === expected[index].role && message.content === expected[index].content);
}

const harness = createAgentHarnessOptions({
  harnessSubdir: 'agent-context-cases',
  loopbackPresetId: 'context-cases-loopback',
  displayName: 'context-cases',
});
const exe = llmExe();
if (!existsSync(exe)) {
  console.error(`tanit-cli not found at ${exe}`);
  process.exit(1);
}

const boot = bootstrapAgentHarness(harness, { exe });
const selected = doc.cases.filter((spec) => only.size === 0 || only.has(spec.id));
let failed = 0;

for (const spec of selected) {
  const sessionDir = join(boot.sessionDir, spec.id);
  plantSessions(sessionDir, spec);
  const seedPath = join(boot.runDir, `${spec.id}-seed.json`);
  writeFileSync(seedPath, JSON.stringify(spec.turn.seed_chat_messages ?? []));
  const extraArgs = [
    '--history-policy', spec.history_policy === 'client_only' ? 'client_only' : 'auto',
    '--seed-file', seedPath,
  ];
  if (Array.isArray(spec.enable_features) && spec.enable_features.includes('ReplayTranscript'))
    extraArgs.push('--memory-features=default,+ReplayTranscript');

  const env = {
    ...boot.env,
    PM_IMAGE_SESSION_DIR: sessionDir,
    PM_CHAT_SESSION_STORE: 'legacy-files',
  };
  if (spec.recall_profile)
    env.PM_LLM_MEMORY_RECALL_PROFILE = spec.recall_profile;

  const round = runAgentRound({
    ...boot.ctx,
    exe,
    env,
    sessionId: 'fixture-home',
    prompt: spec.turn.user_prompt,
    script: [{ text: 'ok' }],
    roundKey: spec.id,
    plannerEnabled: true,
    extraArgs,
  });

  const problems = [];
  if (round.status !== 0)
    problems.push(`exit ${round.status}: ${(round.stderr || round.stdout || round.error || '').slice(0, 500)}`);
  const actual = dialogueFrom(round.json);
  if (!sameDialogue(actual, spec.expect.executor_dialogue)) {
    problems.push(`dialogue\n  expected ${JSON.stringify(spec.expect.executor_dialogue)}\n  actual   ${JSON.stringify(actual)}`);
  }
  const planner = plannerText(round.json);
  const executor = executorText(round.json);
  for (const needle of spec.expect.planner_contains || []) {
    if (!planner.includes(needle))
      problems.push(`planner missing ${JSON.stringify(needle)}`);
  }
  for (const needle of spec.expect.absent_from_both || []) {
    if (planner.includes(needle) || executor.includes(needle))
      problems.push(`present ${JSON.stringify(needle)}`);
  }
  if (problems.length === 0) {
    console.log(`ok  ${spec.id}`);
    continue;
  }
  failed += 1;
  console.log(`FAIL ${spec.id}`);
  for (const problem of problems) console.log(problem);
}

if (failed !== 0) {
  console.error(`${failed} context case${failed === 1 ? '' : 's'} failed`);
  process.exit(1);
}
console.log(`${selected.length} context cases passed`);
