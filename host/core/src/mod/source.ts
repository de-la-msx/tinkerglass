import { MOD_RELEASE_ASSET } from "./release.ts";
/** A mod repository; any name. The mod ID comes from the release's mod.json only. */
export interface ModSource {
  owner: string;
  repo: string;
  url: string;
}

export class ModRepositoryError extends Error {}

export function requireGitHubModTopic(value: unknown, repository: string): void {
  if (!value || typeof value !== "object" || !("topics" in value) ||
      !Array.isArray(value.topics) || !value.topics.includes("tinkerglass-mod"))
    throw new ModRepositoryError(
      `${repository} is not a tinkerglass mod repository: add the "tinkerglass-mod" topic in the GitHub repository's About settings.`,
    );
}

export function modReleaseUrl(source: ModSource, tag: string): string {
  return `${source.url}/releases/tag/${encodeURIComponent(tag)}`;
}

export function modArchiveUrl(source: ModSource, tag: string): string {
  return `${source.url}/releases/download/${encodeURIComponent(tag)}/${MOD_RELEASE_ASSET}`;
}

const REPO = /^[a-z0-9_][a-z0-9._-]{0,99}$/;

function repoName(name: string): string {
  const repo = name.replace(/\.git$/i, "").toLowerCase();
  if (!REPO.test(repo) || repo.includes("..")) throw new Error("invalid repository name");
  return repo;
}

/** Canonical host-keyed repository identity for proxy routes. */
export function modSource(input: string): ModSource {
  let url: URL;
  try { url = new URL(input); } catch { throw new Error("invalid repository URL"); }
  const host = url.hostname;
  if (url.protocol !== "https:" || url.port || url.username || url.password || url.search || url.hash ||
      !/^[a-z0-9]([a-z0-9-]*[a-z0-9])?(\.[a-z0-9]([a-z0-9-]*[a-z0-9])?)+$/.test(host))
    throw new Error("expected an HTTPS forge repository URL");
  const parts = url.pathname.split("/").filter(Boolean);
  if (parts.length < 2 || parts.length > 9 ||
      !parts.slice(0, -1).every((part) => /^[a-z0-9][a-z0-9._-]{0,99}$/i.test(part) && !part.includes("..")))
    throw new Error("invalid repository owner");
  const owner = parts.slice(0, -1).join("/").toLowerCase();
  const repo = repoName(parts.at(-1)!);
  return { owner, repo, url: `https://${host}/${owner}/${repo}` };
}

/** GitHub repository names are case-insensitive; the canonical form is lowercase. */
export function githubModSource(input: string): ModSource {
  let url: URL;
  try { url = new URL(input); } catch { throw new Error("invalid GitHub repository URL"); }
  if (url.protocol !== "https:" || url.hostname !== "github.com" || url.port || url.username || url.password || url.search || url.hash)
    throw new Error("expected an HTTPS github.com repository URL");
  const parts = url.pathname.split("/").filter(Boolean);
  if (parts.length !== 2 || !/^[a-z0-9-]+$/i.test(parts[0]))
    throw new Error("expected a GitHub owner and repository");
  const owner = parts[0].toLowerCase();
  const repo = repoName(parts[1]);
  return { owner, repo, url: `https://github.com/${owner}/${repo}` };
}

export const sameModSource = (a: ModSource, b: ModSource) =>
  a.url === b.url && a.owner === b.owner && a.repo === b.repo;
