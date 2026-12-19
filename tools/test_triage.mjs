// Run the inline github-script with synthetic reports and a local stand-in for GitHub.
// node --test tools/test_triage.mjs
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';

const workflow = readFileSync(new URL('../.github/workflows/triage.yml', import.meta.url), 'utf8');
const script = workflow.split(/^[ ]+script: \|\r?\n/m)[1].replace(/^ {12}/gm, '');
const AsyncFunction = (async () => {}).constructor;
const run = new AsyncFunction('context', 'github', script);

async function triage(body, labels = [], comments = [], title = 'Crash: closed with code 1') {
    const user = {login: 'reporter'};
    const issue = {number: 1, created_at: '2026-12-01', title, user, body, labels: labels.map(name => ({name}))};
    const changes = [];
    const issues = {
        addLabels: ({labels}) => changes.push(...labels),
        removeLabel: ({name}) => changes.push('remove ' + name),
        createComment: ({body}) => changes.push(body),
        updateComment: ({body}) => changes.push(body),
        deleteComment: ({comment_id}) => changes.push('delete ' + comment_id),
    };
    await run({payload: {issue}, repo: {}}, {rest: {issues}, paginate: async () => comments});
    return changes;
}

const attachment = name => '[' + name + '](https://github.com/user-attachments/files/123/' + name + ')';
const excerpt = '**What happened:**\nStarted from RecompLauncher\n```\n[vk] last few lines\n```';

test('a log added above a launcher report clears the previous request (#1737)', async () => {
    const request = {id: 2, body: '<!-- savagewind-triage -->', user: {login: 'github-actions[bot]'}};
    const body = attachment('savagewind.log') + '\n\n' + excerpt;
    assert.deepEqual(await triage(body, ['bug', 'needs-info'], [request]), ['remove needs-info', 'delete 2']);
});

test('logs and problem reports outside the form count, screenshots, saves and launcher excerpts do not', async () => {
    for (const name of ['savagewind.prev.log', 'problem-report-20261215-231500.zip'])
        assert.deepEqual(await triage(excerpt + '\n' + attachment(name)), ['bug']);
    for (const extra of ['', attachment('save.zip'), attachment('savagewind.log.png'),
                         'https://example.org/?url=https://github.com/user-attachments/files/123/savagewind.log']) {
        const [bug, label, message] = await triage(excerpt + '\n' + extra);
        assert.deepEqual([bug, label], ['bug', 'needs-info']);
        assert.match(message, /\*\*savagewind\.log\*\*/);
    }
});

test('a log cited in a regular bug description does not satisfy its empty log section', async () => {
    const body = '### What happened\n\n> See ' + attachment('savagewind.log') + '\n\n### savagewind.log\n\nNo log yet';
    const [label, message] = await triage(body, ['bug'], [], 'Crash on startup');
    assert.equal(label, 'needs-info');
    assert.match(message, /\*\*savagewind\.log\*\*/);
});

test('a launcher attachment leaves both version checks active', async () => {
    const body = attachment('savagewind.log') + '\n### Savage Wind version\nOlder release\n### Game version\n1.8.2';
    const [label, message] = await triage(body, ['bug']);
    assert.equal(label, 'needs-info');
    assert.doesNotMatch(message, /\*\*savagewind\.log\*\*/);
    assert.match(message, /latest release/);
    assert.match(message, /Game version 1\.9\.0/);
});

test('pasted log lines still count in the form or a reply by the reporter', async () => {
    assert.deepEqual(await triage('### savagewind.log\r\n\r\n[vk] test', ['bug']), []);
    assert.deepEqual(await triage(excerpt, ['bug'], [{user: {login: 'reporter'}, body: '[paths] test'}]), []);
});
