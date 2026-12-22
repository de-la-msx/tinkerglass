import { sha256Hex } from "../bundle.ts";
import { device } from "../contract.ts";
import type { GitHubRelease } from "../github-mod.ts";
import { readModRelease } from "./release.ts";
import { modSource, sameModSource, type ModSource } from "./source.ts";

/** Source, tag and sha256 identify a release; `releaseId` and `assetId` are GitHub hints that change when it is recreated. */
export interface ModReleaseIdentity {
  schema: 1;
  source: string;
  tag: string;
  releaseId: number;
  assetId: number;
  sha256: string;
}

export function modReleaseIdentity(value: unknown, source: ModSource): ModReleaseIdentity {
  if (!sameModSource(modSource(source.url), source))
    throw new Error("invalid mod release source");
  if (!value || typeof value !== "object" || Array.isArray(value)) throw new Error("invalid mod release identity");
  const v = value as Record<string, unknown>;
  if (v.schema !== 1 || v.source !== source.url || typeof v.tag !== "string" ||
      typeof v.releaseId !== "number" || !Number.isSafeInteger(v.releaseId) || v.releaseId <= 0 ||
      typeof v.assetId !== "number" || !Number.isSafeInteger(v.assetId) || v.assetId <= 0 ||
      typeof v.sha256 !== "string" || !/^[0-9a-f]{64}$/.test(v.sha256))
    throw new Error("invalid mod release identity");
  return { schema: 1, source: v.source, tag: v.tag, releaseId: v.releaseId, assetId: v.assetId, sha256: v.sha256 };
}

export function releaseIdentity(release: GitHubRelease): ModReleaseIdentity {
  return modReleaseIdentity({
    schema: 1, source: release.source.url, tag: release.tag,
    releaseId: release.releaseId, assetId: release.assetId, sha256: release.digest,
  }, release.source);
}

/** Recheck identity, digest and contents of a downloaded archive. */
export async function verifyModReleaseIdentity(source: ModSource, value: unknown, archive: Uint8Array): Promise<GitHubRelease> {
  const id = modReleaseIdentity(value, source);
  if (!(archive instanceof Uint8Array) || archive.byteLength > device.limits.ram_bytes)
    throw new Error("invalid mod archive");
  if (await sha256Hex(archive) !== id.sha256) throw new Error("mod archive digest mismatch");
  const mod = await readModRelease(archive, id.tag);
  return { source, tag: id.tag, releaseId: id.releaseId, assetId: id.assetId, digest: id.sha256, archive, mod };
}
