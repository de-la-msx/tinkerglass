import { sha256Hex, type Bundle, type BundleMod, type FileEntry } from "../bundle.ts";
import { device } from "../contract.ts";
import type { GitHubRelease } from "../github-mod.ts";
import { isCore } from "./manifest.ts";
import type { ModReleaseIdentity } from "./identity.ts";
import { readModRelease, type ModRelease } from "./release.ts";
import { modSource, sameModSource } from "./source.ts";

function addPanelFiles(id: string, mod: ModRelease, files: Map<string, Uint8Array>, entries: FileEntry[]): void {
  for (const file of mod.meta.panel?.files ?? []) {
    const path = `mods/${id}/${device.files.mod_panel}/${file.path}`;
    const data = mod.panel.get(file.path);
    if (!data || files.has(path)) throw new Error(`invalid panel file ${path}`);
    files.set(path, data);
    entries.push({ ...file, path, mode: "0644", label: "file" });
  }
}

async function addMod(
  mods: BundleMod[], files: Map<string, Uint8Array>, ids: Set<string>, mod: ModRelease,
  identity: Omit<ModReleaseIdentity, "schema"> | { local: true; sha256: string },
): Promise<void> {
  const id = mod.meta.manifest.id;
  if (isCore(id)) throw new Error(`standalone mod cannot use reserved id ${id}`);
  if (ids.has(id)) throw new Error(`duplicate mod id ${id}${"source" in identity ? ` (${identity.source})` : ""}`);
  ids.add(id);
  const entries = [...mod.meta.files];
  for (const [path, data] of mod.files) {
    if (files.has(path)) throw new Error(`duplicate file ${path}`);
    files.set(path, data);
  }
  addPanelFiles(id, mod, files, entries);
  if ("local" in identity) {
    for (const [image, data] of mod.images) {
      const path = `mods/${id}/${device.files.mod_images}/${image}`;
      if (files.has(path)) throw new Error(`duplicate file ${path}`);
      files.set(path, data);
      entries.push({ path, sha256: await sha256Hex(data), size: data.length, mode: "0644", label: "file" });
    }
  }
  const path = `mods/${id}/${device.files.mod_release}`;
  if (files.has(path)) throw new Error(`duplicate file ${path}`);
  const data = new TextEncoder().encode(JSON.stringify({ schema: 1, ...identity, mod: mod.meta }) + "\n");
  files.set(path, data);
  entries.push({ path, sha256: await sha256Hex(data), size: data.length, mode: "0644", label: "file" });
  mods.push({ manifest: mod.meta.manifest, files: entries });
}

/** Combine a platform bundle with independently verified, pinned releases. */
export async function composeMods(platform: Bundle, releases: GitHubRelease[]): Promise<Bundle> {
  if (platform.meta.mods.some((m) => !isCore(m.manifest.id)))
    throw new Error("platform bundle contains non-core mods");
  if (platform.meta.sdk !== device.sdk) throw new Error("unsupported platform SDK");
  const mods: BundleMod[] = [...platform.meta.mods];
  const files = new Map(platform.files);
  const ids = new Set(mods.map((m) => m.manifest.id));
  for (const release of releases) {
    const source = modSource(release.source.url);
    if (!sameModSource(source, release.source))
      throw new Error("release source identity mismatch");
    if (![release.releaseId, release.assetId].every((id) => Number.isSafeInteger(id) && id > 0))
      throw new Error("invalid release identity");
    const digest = await sha256Hex(release.archive);
    if (digest !== release.digest) throw new Error("release archive digest changed");
    const mod = await readModRelease(release.archive, release.tag);
    await addMod(mods, files, ids, mod, {
      source: source.url, tag: release.tag, releaseId: release.releaseId, assetId: release.assetId, sha256: digest,
    });
  }
  return { ...platform, meta: { ...platform.meta, mods }, files };
}

export interface LocalModRelease {
  sha256: string;
  mod: ModRelease;
}

export async function readLocalModRelease(archive: Uint8Array): Promise<LocalModRelease> {
  return { sha256: await sha256Hex(archive), mod: await readModRelease(archive) };
}

/** Add validated local releases, including their unpacked panels, to an install. */
export async function composeLocalMods(bundle: Bundle, releases: LocalModRelease[]): Promise<Bundle> {
  const mods = [...bundle.meta.mods];
  const files = new Map(bundle.files);
  const ids = new Set(mods.map((mod) => mod.manifest.id));
  for (const { sha256, mod } of releases) {
    if (!/^[0-9a-f]{64}$/.test(sha256)) throw new Error("invalid local archive digest");
    await addMod(mods, files, ids, mod, { local: true, sha256 });
  }
  return { ...bundle, meta: { ...bundle.meta, mods }, files };
}
