import assert from "node:assert/strict";
import test from "node:test";
import { createHash } from "node:crypto";
import { mkdtemp, mkdir, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { checkDocumentationRoutes } from "../../scripts/check-static-html.mjs";
import { checkPublication, fetchDeployedReceipt, needsPublication, preparePublication,
    publicationReceipt, publicationSnapshot, writePublicationReceipt } from "../../scripts/website-publication.mjs";

const date = "2026-10-01T12:00:00Z";
const tag = "v29.4-roots.1";
const bytes = Buffer.from("tiny synthetic patch\r\n");
const hash = (body, algorithm = "sha512") => createHash(algorithm).update(body).digest("hex");
const asset = (name = "bitcoin-roots-29.4-roots.1.patch", extra = {}) => ({ id: 10, name, size: bytes.length,
    updated_at: date, digest: `sha256:${hash(bytes, "sha256")}`,
    browser_download_url: `https://github.com/LuganoPlanB/bitcoin-roots/releases/download/${tag}/${name}`, ...extra });
const release = (extra = {}) => ({ id: 1, tag_name: tag, draft: false, prerelease: false,
    published_at: date, updated_at: date, name: "Roots", body: "Notes", target_commitish: "roots/29.4",
    html_url: `https://github.com/LuganoPlanB/bitcoin-roots/releases/tag/${tag}`, assets: [asset()], ...extra });
const revisions = { rpcRelease: { tag, digest: `sha256:${"a".repeat(64)}` }, siteRevision: "a".repeat(40), themeRevision: "b".repeat(40), base: "/bitcoin-roots/" };
const api = (entries) => async (page) => page === 1 ? entries : [];
const snapshot = (entries = [release()], extra = {}) => publicationSnapshot({ ...revisions, api: api(entries), ...extra });
async function directories(t) {
    const path = await mkdtemp(join(tmpdir(), "roots-publication-test-"));
    t.after(() => rm(path, { recursive: true, force: true }));
    const outputDir = join(path, "dist");
    await mkdir(outputDir);
    return { inputDir: join(path, "inputs"), outputDir };
}
async function renderedCatalogue(verified, outputDir, base = revisions.base) {
    await mkdir(join(outputDir, "patches"), { recursive: true });
    await writeFile(join(outputDir, "patches/catalogue.json"), JSON.stringify({ base,
        ...(verified.unsupportedReleases?.length ? { unsupportedReleases: verified.unsupportedReleases } : {}),
        releases: verified.releases.map((release) => ({ tag: release.tag, state: release.patchState,
            sha512: release.integrity?.sha512 ?? null })) }));
}

test("documentation route check imports without generated inputs and accepts every built route", async (t) => {
    const { outputDir } = await directories(t);
    const script = join(outputDir, "check-static-html.mjs");
    await writeFile(script, await readFile(new URL("../../scripts/check-static-html.mjs", import.meta.url)));
    const { checkDocumentationRoutes: isolatedCheck } = await import(pathToFileURL(script).href);
    const routes = ["/README", "/doc/feature-contracts/effective-policy", "/doc/historical/policy-review"];
    for (const route of routes) {
        const filename = join(outputDir, `${route.slice(1)}.html`);
        await mkdir(join(filename, ".."), { recursive: true });
        await writeFile(filename, "<h1>Built source documentation</h1>");
    }
    assert.equal(await isolatedCheck([{ documents: routes.map((link) => ({ link })) }], outputDir), 3);
});

test("documentation route check reports all missing catalogue pages", async (t) => {
    const { outputDir } = await directories(t);
    await mkdir(join(outputDir, "doc"));
    await writeFile(join(outputDir, "doc/roots-features.html"), "<h1>Features</h1>");
    const missing = ["/doc/feature-contracts/subdust", "/doc/historical/policy-review"];
    const groups = [{ documents: ["/doc/roots-features", ...missing].map((link) => ({ link })) }];
    await assert.rejects(checkDocumentationRoutes(groups, outputDir), (error) => {
        assert.match(error.message, /Missing built documentation routes/);
        for (const route of missing) assert.ok(error.message.includes(route), route);
        return true;
    });
});

test("unsupported tag metadata is counted and displayed without blocking source publication", async (t) => {
    const other = release({ id: 123, tag_name: 'not-a-roots-version', assets: [],
        html_url: 'https://github.com/LuganoPlanB/bitcoin-roots/releases/tag/not-a-roots-version' });
    const original = await snapshot([release(), other]);
    const receipt = publicationReceipt(original);
    assert.equal(receipt.releaseCount, 2);
    assert.equal(receipt.availableCount, 1);
    assert.equal(receipt.unsupportedCount, 1);
    assert.equal(needsPublication(await snapshot([release(), { ...other, name: 'Edited unsupported release' }]), receipt), true);
    const dirs = await directories(t);
    const verified = await preparePublication(original, { ...dirs, fetchImpl: async () => new Response(bytes) });
    await renderedCatalogue(verified, dirs.outputDir);
    await writePublicationReceipt(original, dirs);
    assert.equal(JSON.parse(await readFile(join(dirs.outputDir, 'deployment.json'), 'utf8')).unsupportedCount, 1);
    const rendered = JSON.parse(await readFile(join(dirs.outputDir, 'patches/catalogue.json'), 'utf8'));
    delete rendered.unsupportedReleases;
    await writeFile(join(dirs.outputDir, 'patches/catalogue.json'), JSON.stringify(rendered));
    await assert.rejects(writePublicationReceipt(original, dirs), /Rendered catalogue differs/);
});

test("same complete inventory and revisions skip publication regardless of API ordering or cache presence", async () => {
    const entries = [release(), release({ id: 2, tag_name: "v29.3-roots.1", assets: [],
        html_url: "https://github.com/LuganoPlanB/bitcoin-roots/releases/tag/v29.3-roots.1" })];
    const original = await snapshot(entries);
    const reordered = await snapshot(entries.toReversed());
    assert.equal(original.fingerprint, reordered.fingerprint);
    assert.equal(needsPublication(reordered, publicationReceipt(original)), false);
    assert.equal(needsPublication(reordered, null), true);
    assert.equal(needsPublication(reordered, {}), true);
    assert.equal(needsPublication(reordered, { ...publicationReceipt(original), schemaVersion: 0 }), true);
    // Public receipt, not local cache/input contents, decides whether to build.
    assert.equal(needsPublication(reordered, { fingerprint: original.fingerprint }), true);
});

test("added, deleted, edited, unavailable and replaced inputs invalidate the deployed receipt", async () => {
    const original = await snapshot();
    const receipt = publicationReceipt(original);
    const other = release({ id: 2, tag_name: "v30.3-roots.1", assets: [],
        html_url: "https://github.com/LuganoPlanB/bitcoin-roots/releases/tag/v30.3-roots.1" });
    const changes = [[], [release(), other], [release({ assets: [] })],
        [release({ body: "Edited notes" })], [release({ name: "Edited name" })],
        [release({ updated_at: "2026-10-02T12:00:00Z" })], [release({ target_commitish: "different" })],
        [release({ prerelease: true })], [release({ published_at: "2026-10-02T12:00:00Z" })],
        [release({ id: 3 })]];
    for (const property of [{ id: 20 }, { size: 99 }, { updated_at: "2026-10-02T12:00:00Z" },
        { digest: `sha256:${"f".repeat(64)}` }, { digest: null }]) {
        changes.push([release({ assets: [asset(undefined, property)] })]);
    }
    for (const name of ["SHA512SUMS", "SHA512SUMS.asc"]) {
        const withChecksum = await snapshot([release({ assets: [asset(), asset(name, { id: 11 })] })]);
        assert.equal(needsPublication(withChecksum, receipt), true);
        for (const property of [{ id: 12 }, { size: 100 }, { updated_at: "2026-10-02T12:00:00Z" },
            { digest: `sha256:${"c".repeat(64)}` }]) {
            const edited = await snapshot([release({ assets: [asset(), asset(name, { id: 11, ...property })] })]);
            assert.equal(needsPublication(edited, publicationReceipt(withChecksum)), true);
        }
        assert.equal(needsPublication(original, publicationReceipt(withChecksum)), true);
    }
    for (const entries of changes) assert.equal(needsPublication(await snapshot(entries), receipt), true);
    for (const change of [{ siteRevision: "c".repeat(40) }, { themeRevision: "d".repeat(40) }, { base: "/" }]) {
        assert.equal(needsPublication(await snapshot(undefined, change), receipt), true);
    }
    assert.equal(needsPublication(await snapshot([release(), { draft: true }]), receipt), false);
    // Missing -> available is a change too; absence is never an API failure.
    assert.equal(needsPublication(original, publicationReceipt(await snapshot([release({ assets: [] })]))), true);
});

test("check authenticates release metadata requests and reads the deployment receipt without credentials", async (t) => {
    const { inputDir } = await directories(t);
    const expected = await snapshot();
    const calls = [];
    const token = "ghs_publication_test_token";
    const metadataUrl = "https://api.github.com/repos/LuganoPlanB/bitcoin-roots/releases";
    const latest = release({ assets: [asset("bitcoin-roots-linux-x86_64.tar.gz", { digest: revisions.rpcRelease.digest })] });
    t.mock.method(globalThis, "fetch", async (url, options) => {
        assert.equal(options.headers.Authorization, `Bearer ${token}`);
        assert.equal(options.redirect, "error");
        calls.push(url);
        if (url === `${metadataUrl}/latest`) return Response.json(latest);
        if (url === `${metadataUrl}?per_page=100&page=1`) return Response.json([release(), { draft: true, body: token }]);
        assert.equal(url, `${metadataUrl}?per_page=100&page=2`);
        return Response.json([]);
    });
    const { siteRevision, themeRevision, base } = revisions;
    const result = await checkPublication({ siteRevision, themeRevision, base, token, inputDir,
        siteUrl: "https://example.com/bitcoin-roots",
        fetchImpl: async (url, options) => {
            assert.match(url, /^https:\/\/example.com\/bitcoin-roots\/deployment.json\?refresh=\d+$/);
            assert.equal(options.redirect, "error");
            assert.equal(options.cache, "no-store");
            assert.equal(options.headers.Authorization, undefined);
            return new Response(JSON.stringify(publicationReceipt(expected)));
        } });
    assert.deepEqual(calls, [`${metadataUrl}/latest`, `${metadataUrl}?per_page=100&page=1`, `${metadataUrl}?per_page=100&page=2`]);
    assert.equal(result.changed, false);
    assert.deepEqual(JSON.parse(await readFile(join(inputDir, "publication.json"))), expected);
});

test("missing or malformed receipts force publication; transient HTTP, timeout and size errors stop it", async () => {
    const url = "https://example.com/bitcoin-roots/";
    assert.equal(await fetchDeployedReceipt(url, { fetchImpl: async () => new Response(null, { status: 404 }) }), null);
    assert.equal(await fetchDeployedReceipt(url, { fetchImpl: async () => new Response("<html>old site</html>") }), null);
    for (const status of [403, 429, 500]) await assert.rejects(fetchDeployedReceipt(url,
        { fetchImpl: async () => new Response("hidden body", { status }) }), new RegExp(`HTTP ${status}`));
    await assert.rejects(fetchDeployedReceipt(url, { maxBytes: 2, fetchImpl: async () => new Response("large") }), /byte limit/);
    await assert.rejects(fetchDeployedReceipt(url, { timeoutMs: 5,
        fetchImpl: (_url, { signal }) => new Promise((_resolve, reject) => signal.addEventListener("abort", () => reject(new Error("aborted")))) }), /aborted/);
    for (const value of ["http://example.com", "https://user@example.com/", "https://example.com/?token=secret"]) {
        await assert.rejects(fetchDeployedReceipt(value), /Pages URL/);
    }
});

test("checked snapshot prepares cold/warm inputs without rediscovery; receipt requires exact verified inventory", async (t) => {
    const directories_ = await directories(t);
    const original = await snapshot();
    let downloads = 0;
    const options = { ...directories_, fetchImpl: async () => { downloads++; return new Response(bytes); } };
    const cold = await preparePublication(original, options);
    assert.equal(downloads, 1);
    assert.equal(cold.releases[0].integrity.platformDigest, "verified");
    await preparePublication(original, { ...directories_, fetchImpl: async () => { throw new Error("warm network unnecessary"); } });
    await assert.rejects(writePublicationReceipt(original, directories_), /ENOENT/);
    await renderedCatalogue(cold, directories_.outputDir, "/");
    await assert.rejects(writePublicationReceipt(original, directories_), /Rendered catalogue differs/);
    await renderedCatalogue(cold, directories_.outputDir);
    await writePublicationReceipt(original, directories_);
    assert.deepEqual(JSON.parse(await readFile(join(directories_.outputDir, "deployment.json"))), publicationReceipt(original));
    await assert.rejects(writePublicationReceipt(await snapshot([release({ assets: [] })]), directories_), /differs/);
    await assert.rejects(preparePublication({ ...original, fingerprint: "f".repeat(64) }, options), /snapshot/);
});

test("discovery, integrity and receipt errors preserve the previous catalogue and deployed evidence", async (t) => {
    const directories_ = await directories(t);
    const original = await snapshot();
    const verified = await preparePublication(original, { ...directories_, fetchImpl: async () => new Response(bytes) });
    await renderedCatalogue(verified, directories_.outputDir);
    await writePublicationReceipt(original, directories_);
    const cataloguePath = join(directories_.inputDir, "catalogue.json");
    const receiptPath = join(directories_.outputDir, "deployment.json");
    const before = await readFile(cataloguePath);
    const deployed = await readFile(receiptPath);
    await assert.rejects(checkPublication({ ...revisions, ...directories_, siteUrl: "https://example.com/",
        api: async () => { throw new Error("API failure"); } }), /API failure/);
    const replaced = await snapshot([release({ assets: [asset(undefined, { id: 99 })] })]);
    await assert.rejects(preparePublication(replaced, { ...directories_, fetchImpl: async () => new Response(Buffer.alloc(bytes.length)) }), /digest/i);
    assert.deepEqual(await readFile(cataloguePath), before);
    assert.deepEqual(await readFile(receiptPath), deployed);
    await writeFile(cataloguePath, "{}");
    await assert.rejects(writePublicationReceipt(original, directories_));
    assert.deepEqual(await readFile(receiptPath), deployed);
});

test("workflow serializes current-main discovery through deploy, gates expensive work, and isolates Pages authority", async () => {
    const workflow = await readFile(fileURLToPath(new URL("../../../../.github/workflows/deploy-docs.yml", import.meta.url)), "utf8");
    assert.match(workflow, /schedule:\s*\n\s*- cron: '17 \*\/6 \* \* \*'/);
    assert.match(workflow, /workflow_dispatch:/);
    assert.match(workflow, /repository_dispatch:\s*\n\s*types: \[release-published\]/);
    assert.doesNotMatch(workflow, /github\.event\.client_payload/);
    assert.match(workflow, /push:\s*\n\s*branches:\s*\n\s*- main/);
    assert.doesNotMatch(workflow, /\n\s*(release|pull_request|pull_request_target):/);
    assert.match(workflow, /concurrency:\s*\n\s*group: pages\s*\n\s*cancel-in-progress: false/);
    assert.match(workflow, /ref: main/);
    assert.match(workflow, /SITE_REVISION: \$\{\{ steps\.roots\.outputs\.commit \}\}/);
    const [build, deploy] = workflow.split(/\n  deploy:/);
    assert.doesNotMatch(build, /pages: write|id-token: write/);
    const inventory = build.split(/\n      - name: /).find((step) => step.startsWith("Check complete public inventory"));
    assert.match(inventory, /\n          GITHUB_TOKEN: \$\{\{ github\.token \}\}/);
    assert.equal((workflow.match(/GITHUB_TOKEN/g) ?? []).length, 1);
    assert.equal((workflow.match(/github\.token/g) ?? []).length, 1);
    assert.match(deploy, /pages: write/);
    assert.match(deploy, /id-token: write/);
    for (const section of [build, deploy]) {
        assert.match(section, /github\.repository == 'LuganoPlanB\/bitcoin-roots'/);
        assert.match(section, /github\.ref == 'refs\/heads\/main'/);
    }
    for (const name of ["Set up Node.js\n", "Install website", "Test website",
        "Restore verified", "Fetch and verify", "Build website", "Add validated", "Upload GitHub"]) {
        const step = build.split(/\n      - name: /).find((step) => step.startsWith(name));
        assert.ok(step, name);
        assert.match(step, /if: steps\.inventory\.outputs\.changed == 'true'/, name);
    }
    assert.match(deploy, /needs: build/);
    assert.match(deploy, /if: needs\.build\.outputs\.changed == 'true'/);
    assert.ok(build.indexOf("website-publication.mjs prepare") < build.indexOf("run: npm run build"));
    assert.ok(build.indexOf("run: npm run build") < build.indexOf("website-publication.mjs receipt"));
    assert.ok(build.indexOf("website-publication.mjs receipt") < build.indexOf("actions/upload-pages-artifact"));
    assert.doesNotMatch(workflow, /secrets\.|--clobber|gh release|release: write|contents: write/);
});

test("documentation test workflow runs on ordinary pull requests with read-only authority", async () => {
    const workflow = await readFile(fileURLToPath(new URL("../../../../.github/workflows/test-docs.yml", import.meta.url)), "utf8");
    const trigger = workflow.match(/^on:\n([\s\S]*?)\npermissions:/m);
    assert.ok(trigger);
    assert.equal(trigger[1].trim(), "pull_request:");
    assert.match(workflow, /^permissions:\n  contents: read\n/m);
    assert.doesNotMatch(workflow, /^[\t ]+permissions:|\bwrite\b|\benvironment:|secrets[.\[]/mi);
    const steps = workflow.split(/\n      - name: /).slice(1);
    const build = steps.find((step) => step.startsWith("Build website and check static output\n"));
    assert.ok(build);
    assert.match(build, /\n        env:\n          GITHUB_TOKEN: \$\{\{ github\.token \}\}\n?$/);
    assert.equal((workflow.match(/github\.token/g) ?? []).length, 1);
    assert.equal((workflow.match(/GITHUB_TOKEN/g) ?? []).length, 1);
    for (const step of steps.filter((step) => step !== build)) assert.doesNotMatch(step, /GITHUB_TOKEN|github\.token/);
    assert.doesNotMatch(workflow, /pages:|id-token:|configure-pages|upload-.*artifact|deploy-pages|website-publication\.mjs|gh release/);
    assert.match(workflow, /group: docs-tests-\$\{\{ github\.event\.pull_request\.number \}\}/);
    assert.match(workflow, /cancel-in-progress: true/);
});

test("documentation test workflow checks out the immutable PR without stored credentials", async () => {
    const workflow = await readFile(fileURLToPath(new URL("../../../../.github/workflows/test-docs.yml", import.meta.url)), "utf8");
    const steps = workflow.split(/\n      - name: /).slice(1);
    const roots = steps.find((step) => step.startsWith("Check out Bitcoin Roots\n"));
    assert.ok(roots);
    assert.match(roots, /uses: actions\/checkout@v6/);
    assert.match(roots, /persist-credentials: false/);
    assert.match(roots, /repository: \$\{\{ github\.event\.pull_request\.head\.repo\.full_name \}\}/);
    assert.match(roots, /ref: \$\{\{ github\.event\.pull_request\.head\.sha \}\}/);
    assert.match(roots, /path: bitcoin-roots\n/);
});

test("the locked theme matches the revision recorded in the Pages receipt", async () => {
    const workflow = await readFile(new URL("../../../../.github/workflows/deploy-docs.yml", import.meta.url), "utf8");
    const lock = JSON.parse(await readFile(new URL("../../package-lock.json", import.meta.url), "utf8"));
    const revision = workflow.match(/THEME_REVISION: ([a-f0-9]{40})\n/);
    assert.ok(revision);
    const theme = lock.packages["node_modules/lugano-planb-vite-theme"];
    assert.equal(theme.resolved, `https://codeload.github.com/LuganoPlanB/vite-theme/tar.gz/${revision[1]}`);
    assert.match(theme.integrity, /^sha512-/);
});

test("documentation test workflow runs the locked website suite and production-base static build only", async () => {
    const workflow = await readFile(fileURLToPath(new URL("../../../../.github/workflows/test-docs.yml", import.meta.url)), "utf8");
    const steps = workflow.split(/\n      - name: /).slice(1);
    assert.equal(steps.length, 5);
    assert.deepEqual([...workflow.matchAll(/uses: (\S+)/g)].map((match) => match[1]),
        ["actions/checkout@v6", "actions/setup-node@v6"]);
    const node = steps.find((step) => step.startsWith("Set up Node.js\n"));
    assert.ok(node);
    assert.match(node, /node-version: 24/);
    assert.match(node, /cache-dependency-path: bitcoin-roots\/doc\/website\/package-lock.json/);
    const commands = steps.filter((step) => /\n        run:/.test(step));
    assert.deepEqual(commands.map((step) => step.match(/\n        run: (.+)/)[1]),
        ["npm ci", "npm test", "npm run releases:build"]);
    for (const step of commands) {
        assert.match(step, /working-directory: bitcoin-roots\/doc\/website/);
        assert.doesNotMatch(step, /\n\s+if:/);
    }
    assert.match(workflow, /DOCS_BASE: \/bitcoin-roots\//);
    assert.match(workflow, /timeout-minutes: 15/);
});

test("a different stable RPC source invalidates the deployed receipt", async () => {
    const receipt = publicationReceipt(await snapshot());
    const rpcRelease = { ...revisions.rpcRelease, digest: `sha256:${"c".repeat(64)}` };
    assert.equal(needsPublication(await snapshot([release()], { rpcRelease }), receipt), true);
});
