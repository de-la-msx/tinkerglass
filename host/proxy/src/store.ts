import { createHash, randomBytes } from "node:crypto";
import { closeSync, mkdirSync, openSync, readFileSync, renameSync, rmSync, writeFileSync } from "node:fs";
import { open, type FileHandle } from "node:fs/promises";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { rcompare, valid } from "semver";

export interface ModRow {
  key: string; host: string; url: string;
  downloads: number; stars: number | null;
}
export interface ReleaseRow {
  mod: string; tag: string; mod_id: string; release_id: number; asset_id: number; sha256: string; size: number;
  manifest: string; downloads: number; yanked: string | null;
}
export interface ReleasePinRow {
  mod: string; tag: string; release_id: number; asset_id: number; sha256: string; size: number;
}
export interface ReleaseImageRow {
  mod: string; tag: string; mod_id: string; variant_sha256: string; image_index: number;
  path: string; sha256: string; size: number; media_type: string;
}
export interface CheckRow { checked_at: string; error: string | null; }

const sha256 = (bytes: Uint8Array) => createHash("sha256").update(bytes).digest("hex");
const HEX = /^[0-9a-f]{64}$/;

export class Store {
  readonly db: DatabaseSync;
  readonly dir: string;
  private readonly verifiedBlobs = new Map<string, string>();
  constructor(dir: string) {
    this.dir = dir;
    mkdirSync(join(dir, "sha256"), { recursive: true });
    mkdirSync(join(dir, "bundles"), { recursive: true });
    this.db = new DatabaseSync(join(dir, "db.sqlite"));
    this.db.exec("PRAGMA busy_timeout = 5000");
    this.db.exec("PRAGMA journal_mode = WAL");
    this.db.exec("BEGIN IMMEDIATE");
    try {
      this.db.exec(`
        CREATE TABLE IF NOT EXISTS mods (
          key TEXT PRIMARY KEY, host TEXT NOT NULL, url TEXT NOT NULL,
          downloads INTEGER NOT NULL DEFAULT 0, stars INTEGER, latest TEXT);
        CREATE TABLE IF NOT EXISTS releases (
          mod TEXT NOT NULL, tag TEXT NOT NULL, mod_id TEXT NOT NULL, release_id INTEGER NOT NULL, asset_id INTEGER NOT NULL,
          sha256 TEXT NOT NULL, size INTEGER NOT NULL, manifest TEXT NOT NULL, downloads INTEGER NOT NULL DEFAULT 0,
          PRIMARY KEY (mod, tag, mod_id, sha256),
          UNIQUE (mod, tag, asset_id));
        CREATE TABLE IF NOT EXISTS release_pins (
          mod TEXT NOT NULL, tag TEXT NOT NULL, release_id INTEGER NOT NULL, asset_id INTEGER NOT NULL,
          sha256 TEXT NOT NULL, size INTEGER NOT NULL, PRIMARY KEY (mod, tag, asset_id));
        CREATE TABLE IF NOT EXISTS pending_blob_cleanup (
          mod TEXT NOT NULL, tag TEXT NOT NULL, mod_id TEXT NOT NULL, sha256 TEXT NOT NULL,
          PRIMARY KEY (mod, tag, mod_id, sha256));
        CREATE TABLE IF NOT EXISTS release_images (
          mod TEXT NOT NULL, tag TEXT NOT NULL, mod_id TEXT NOT NULL, variant_sha256 TEXT NOT NULL, image_index INTEGER NOT NULL,
          path TEXT NOT NULL, sha256 TEXT NOT NULL, size INTEGER NOT NULL, media_type TEXT NOT NULL,
          PRIMARY KEY (mod, tag, mod_id, variant_sha256, image_index),
          UNIQUE (mod, tag, mod_id, variant_sha256, path));
        CREATE TABLE IF NOT EXISTS bundles (digest TEXT NOT NULL, id TEXT NOT NULL, PRIMARY KEY (digest, id));
        CREATE TABLE IF NOT EXISTS checks (digest TEXT PRIMARY KEY, checked_at TEXT NOT NULL, error TEXT);
        CREATE TABLE IF NOT EXISTS lookup_generations (digest TEXT PRIMARY KEY, generation INTEGER NOT NULL);
      `);
      let currentVersion = (this.db.prepare("PRAGMA user_version").get() as { user_version: number }).user_version;
      if (currentVersion > 9) throw new Error(`unsupported proxy database version ${currentVersion}`);
      if (currentVersion < 2) {
        const columns = this.db.prepare("PRAGMA table_info(releases)").all() as unknown as { name: string }[];
        if (!columns.some((column) => column.name === "mod_id")) {
          this.db.exec(`ALTER TABLE releases RENAME TO releases_old;
            CREATE TABLE releases (
              mod TEXT NOT NULL, tag TEXT NOT NULL, mod_id TEXT NOT NULL, release_id INTEGER NOT NULL,
              asset_id INTEGER NOT NULL, sha256 TEXT NOT NULL, size INTEGER NOT NULL, manifest TEXT NOT NULL,
              downloads INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (mod, tag, mod_id, sha256),
              UNIQUE (mod, tag, asset_id));`);
          const rows = this.db.prepare("SELECT * FROM releases_old").all() as unknown as
            { mod: string; tag: string; release_id: number; asset_id: number; sha256: string; size: number;
              manifest: string; downloads: number }[];
          const insert = this.db.prepare(`INSERT INTO releases
            (mod, tag, mod_id, release_id, asset_id, sha256, size, manifest, downloads)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)`);
          for (const row of rows) {
            const manifest: unknown = JSON.parse(row.manifest);
            if (!manifest || typeof manifest !== "object" || !("id" in manifest) ||
                typeof manifest.id !== "string" || !/^[a-z][a-z0-9_]{1,31}$/.test(manifest.id))
              throw new Error(`cannot migrate release ${row.mod}@${row.tag}: invalid manifest id`);
            insert.run(row.mod, row.tag, manifest.id, row.release_id, row.asset_id, row.sha256,
              row.size, row.manifest, row.downloads);
          }
          this.db.exec("DROP TABLE releases_old");
        } else if (columns.some((column) => column.name === "first_seen")) {
          this.db.exec("ALTER TABLE releases DROP COLUMN first_seen");
        }
        const modColumns = this.db.prepare("PRAGMA table_info(mods)").all() as unknown as { name: string }[];
        for (const name of ["first_seen", "last_seen"])
          if (modColumns.some((column) => column.name === name))
            this.db.exec(`ALTER TABLE mods DROP COLUMN ${name}`);
        this.db.exec("PRAGMA user_version = 2");
        currentVersion = 2;
      }
      if (currentVersion < 3) {
        const currentColumns = this.db.prepare("PRAGMA table_info(releases)").all() as unknown as { name: string }[];
        if (!currentColumns.some((column) => column.name === "yanked"))
          this.db.exec("ALTER TABLE releases ADD COLUMN yanked TEXT");
        this.db.exec("PRAGMA user_version = 3");
        currentVersion = 3;
      }
      if (currentVersion < 4) {
        this.db.exec(`INSERT OR IGNORE INTO release_pins (mod, tag, release_id, asset_id, sha256, size)
          SELECT mod, tag, release_id, asset_id, sha256, size FROM releases`);
        this.db.exec("PRAGMA user_version = 4");
        currentVersion = 4;
      }
      if (currentVersion < 5) {
        this.db.exec("PRAGMA user_version = 5");
        currentVersion = 5;
      }
      if (currentVersion < 6) {
        this.db.exec("PRAGMA user_version = 6");
        currentVersion = 6;
      }
      if (currentVersion < 7) {
        this.db.exec("PRAGMA user_version = 7");
        currentVersion = 7;
      }
      if (currentVersion < 8) {
        const columns = this.db.prepare("PRAGMA table_info(release_images)").all() as unknown as { name: string }[];
        if (!columns.some((column) => column.name === "variant_sha256")) {
          this.db.exec(`ALTER TABLE release_images RENAME TO release_images_old;
            CREATE TABLE release_images (
              mod TEXT NOT NULL, tag TEXT NOT NULL, mod_id TEXT NOT NULL, variant_sha256 TEXT NOT NULL,
              image_index INTEGER NOT NULL, path TEXT NOT NULL, sha256 TEXT NOT NULL, size INTEGER NOT NULL,
              media_type TEXT NOT NULL, PRIMARY KEY (mod, tag, mod_id, variant_sha256, image_index),
              UNIQUE (mod, tag, mod_id, variant_sha256, path));
            INSERT INTO release_images
              (mod, tag, mod_id, variant_sha256, image_index, path, sha256, size, media_type)
            SELECT i.mod, i.tag, i.mod_id, r.sha256, i.image_index, i.path, i.sha256, i.size, i.media_type
              FROM release_images_old i JOIN releases r
              ON r.mod = i.mod AND r.tag = i.tag AND r.mod_id = i.mod_id;
            DROP TABLE release_images_old;`);
        }
        this.db.exec("PRAGMA user_version = 8");
        currentVersion = 8;
      }
      if (currentVersion < 9) {
        const columns = this.db.prepare("PRAGMA table_info(bundles)").all() as unknown as { name: string }[];
        if (!columns.some((column) => column.name === "github_id"))
          this.db.exec("ALTER TABLE bundles ADD COLUMN github_id INTEGER");
        this.db.exec("PRAGMA user_version = 9");
      }
      this.db.exec("COMMIT");
    } catch (error) {
      this.db.exec("ROLLBACK");
      this.db.close();
      throw error;
    }
    this.db.exec("CREATE INDEX IF NOT EXISTS releases_sha ON releases (sha256)");
  }

  close() { this.db.close(); }

  mods(): ModRow[] { return this.db.prepare("SELECT * FROM mods").all() as unknown as ModRow[]; }
  mod(key: string): ModRow | undefined {
    return this.db.prepare("SELECT * FROM mods WHERE key = ?").get(key) as unknown as ModRow | undefined;
  }
  releases(key: string): ReleaseRow[] {
    const rows = this.db.prepare("SELECT * FROM releases WHERE mod = ?").all(key) as unknown as ReleaseRow[];
    const v = (tag: string) => valid(tag.replace(/^v/, "")) ?? "0.0.0";
    return rows.sort((a, b) => rcompare(v(a.tag), v(b.tag)) || a.tag.localeCompare(b.tag) ||
      a.mod_id.localeCompare(b.mod_id) || a.sha256.localeCompare(b.sha256));
  }
  release(key: string, tag: string): ReleaseRow[] {
    return this.db.prepare("SELECT * FROM releases WHERE mod = ? AND tag = ? ORDER BY mod_id, sha256")
      .all(key, tag) as unknown as ReleaseRow[];
  }
  releasePins(key: string, tag: string): ReleasePinRow[] {
    return this.db.prepare("SELECT * FROM release_pins WHERE mod = ? AND tag = ? ORDER BY asset_id")
      .all(key, tag) as unknown as ReleasePinRow[];
  }
  /** Move a release to new upstream ids; contents are unchanged. */
  repin(key: string, tag: string, releaseId: number, assets: [from: number, to: number][]) {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      const current = this.db.prepare("SELECT release_id, asset_id FROM release_pins WHERE mod = ? AND tag = ? ORDER BY asset_id")
        .all(key, tag) as unknown as { release_id: number; asset_id: number }[];
      const expectedFrom = assets.map(([from]) => from).sort((a, b) => a - b);
      const expectedTo = assets.map(([, to]) => to).sort((a, b) => a - b);
      const currentIds = current.map((row) => row.asset_id);
      if (current.length === expectedTo.length &&
          current.every((row) => row.release_id === releaseId) &&
          currentIds.every((id, i) => id === expectedTo[i])) {
        this.db.exec("COMMIT");
        return;
      }
      if (current.length !== expectedFrom.length || !currentIds.every((id, i) => id === expectedFrom[i]))
        throw new Error("stale repin mapping");
      for (const table of ["releases", "release_pins"]) {
        this.db.prepare(`UPDATE ${table} SET release_id = ?, asset_id = -asset_id WHERE mod = ? AND tag = ?`).run(releaseId, key, tag);
        const move = this.db.prepare(`UPDATE ${table} SET asset_id = ? WHERE mod = ? AND tag = ? AND asset_id = ?`);
        for (const [from, to] of assets) move.run(to, key, tag, -from);
      }
      this.db.exec("COMMIT");
    } catch (error) {
      this.db.exec("ROLLBACK");
      throw error;
    }
  }
  releaseImage(key: string, tag: string, modId: string, variantSha256: string, index: number): ReleaseImageRow | undefined {
    return this.db.prepare(`SELECT mod, tag, mod_id, variant_sha256, image_index, path, sha256, size, media_type
      FROM release_images WHERE mod = ? AND tag = ? AND mod_id = ? AND variant_sha256 = ? AND image_index = ?
      AND EXISTS (SELECT 1 FROM releases WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?)`)
      .get(key, tag, modId, variantSha256, index, key, tag, modId, variantSha256) as unknown as ReleaseImageRow | undefined;
  }
  variant(key: string, tag: string, modId: string, digest: string): ReleaseRow | undefined {
    return this.db.prepare("SELECT * FROM releases WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?")
      .get(key, tag, modId, digest) as unknown as ReleaseRow | undefined;
  }
  releasesByDigest(digest: string, host: string): (ReleaseRow & { url: string })[] {
    return this.db.prepare("SELECT r.*, m.url AS url FROM releases r JOIN mods m ON m.key = r.mod WHERE r.sha256 = ? AND m.host = ?")
      .all(digest, host) as unknown as (ReleaseRow & { url: string })[];
  }

  touchMod(m: { key: string; host: string; url: string }) {
    this.db.prepare("INSERT INTO mods (key, host, url) VALUES (?, ?, ?) ON CONFLICT(key) DO NOTHING")
      .run(m.key, m.host, m.url);
  }
  addModRelease(m: { key: string; host: string; url: string },
    rows: Omit<ReleaseRow, "downloads" | "yanked">[], staged: { digest: string; path: string }[] = [],
    images: Omit<ReleaseImageRow, "mod" | "tag">[] = []) {
    this.db.exec("BEGIN IMMEDIATE");
    const published: string[] = [];
    try {
      this.touchMod(m);
      if (this.release(m.key, rows[0].tag).length) {
        this.db.exec("COMMIT");
        return false;
      }
      const insert = this.db.prepare(`INSERT INTO releases
        (mod, tag, mod_id, release_id, asset_id, sha256, size, manifest)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?)`);
      const pin = this.db.prepare(`INSERT INTO release_pins (mod, tag, release_id, asset_id, sha256, size)
        VALUES (?, ?, ?, ?, ?, ?)`);
      const image = this.db.prepare(`INSERT INTO release_images
          (mod, tag, mod_id, variant_sha256, image_index, path, sha256, size, media_type)
          VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)`);
      for (const r of rows) {
        insert.run(r.mod, r.tag, r.mod_id, r.release_id, r.asset_id, r.sha256, r.size, r.manifest);
        pin.run(r.mod, r.tag, r.release_id, r.asset_id, r.sha256, r.size);
      }
      for (const item of images)
        image.run(m.key, rows[0].tag, item.mod_id, item.variant_sha256, item.image_index,
          item.path, item.sha256, item.size, item.media_type);
      for (const blob of staged) {
        this.commitStagedBlob(blob.digest, blob.path);
        published.push(blob.digest);
      }
      this.db.exec("COMMIT");
      return true;
    } catch (error) {
      try {
        for (const digest of published) {
          if (!this.db.prepare(`SELECT 1 FROM releases WHERE sha256 = ? AND NOT (mod = ? AND tag = ?) LIMIT 1`)
            .get(digest, m.key, rows[0].tag) &&
            !this.db.prepare(`SELECT 1 FROM release_images WHERE sha256 = ? AND NOT (mod = ? AND tag = ?) LIMIT 1`)
              .get(digest, m.key, rows[0].tag)) {
            rmSync(join(this.dir, "sha256", digest), { force: true });
            this.verifiedBlobs.delete(digest);
          }
        }
      } finally { this.db.exec("ROLLBACK"); }
      throw error;
    }
  }
  setStars(key: string, stars: number) { this.db.prepare("UPDATE mods SET stars = ? WHERE key = ?").run(stars, key); }
  countDownload(row: ReleaseRow) {
    this.db.prepare("UPDATE mods SET downloads = downloads + 1 WHERE key = ?").run(row.mod);
    this.db.prepare("UPDATE releases SET downloads = downloads + 1 WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?")
      .run(row.mod, row.tag, row.mod_id, row.sha256);
  }
  setYank(key: string, tag: string, modId: string, digest: string, reason: string): boolean {
    return this.db.prepare(`UPDATE releases SET yanked = ?
      WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?`)
      .run(reason, key, tag, modId, digest).changes > 0;
  }
  deleteYank(key: string, tag: string, modId: string, digest: string): boolean {
    return this.db.prepare(`UPDATE releases SET yanked = NULL
      WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ? AND yanked IS NOT NULL`)
      .run(key, tag, modId, digest).changes > 0;
  }

  deleteRepo(key: string): boolean {
    return this.deleteCached("mod = ?", [key], key);
  }
  deleteRelease(key: string, tag: string): boolean {
    return this.deleteCached("mod = ? AND tag = ?", [key, tag]);
  }
  deleteMod(key: string, tag: string, modId: string): boolean {
    return this.deleteCached("mod = ? AND tag = ? AND mod_id = ?", [key, tag, modId]);
  }
  deleteVariant(key: string, tag: string, modId: string, digest: string): boolean {
    const ownerValues = [key, tag, modId];
    const pending = this.db.prepare(`SELECT 1 FROM pending_blob_cleanup
      WHERE mod = ? AND tag = ? AND mod_id = ? LIMIT 1`).get(...ownerValues) !== undefined;
    const deleted = this.deleteCached("mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?", [key, tag, modId, digest]);
    if (!deleted && pending) {
      this.cleanupPending("mod = ? AND tag = ? AND mod_id = ?", ownerValues);
      return true;
    }
    return deleted;
  }
  /** Removes single bundles; keeps the lookup status so they are not fetched again at once. */
  deleteBundles(digest: string, ids: string[]) {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      for (const id of ids) this.db.prepare("DELETE FROM bundles WHERE digest = ? AND id = ?").run(digest, id);
      this.invalidateLookup(digest);
      this.removeUnreferencedBundles(ids);
      this.db.exec("COMMIT");
    } catch (error) {
      this.db.exec("ROLLBACK");
      throw error;
    }
  }
  deleteAttestations(digest: string) {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      const ids = this.bundleIds(digest);
      this.db.prepare("DELETE FROM bundles WHERE digest = ?").run(digest);
      this.db.prepare("DELETE FROM checks WHERE digest = ?").run(digest);
      this.invalidateLookup(digest);
      this.removeUnreferencedBundles(ids);
      this.db.exec("COMMIT");
    } catch (error) {
      this.db.exec("ROLLBACK");
      throw error;
    }
  }

  private deleteCached(where: string, values: (string | number)[], repoKey?: string): boolean {
    this.db.exec("BEGIN IMMEDIATE");
    let owners: { mod: string; tag: string; mod_id: string; sha256: string }[] = [];
    try {
      const rows = this.db.prepare(`SELECT mod, tag, mod_id, sha256 FROM releases WHERE ${where}`).all(...values) as unknown as
        { mod: string; tag: string; mod_id: string; sha256: string }[];
      owners = [...new Map(rows.map((row) => [`${row.mod}\0${row.tag}\0${row.mod_id}`, row])).values()];
      const pending = this.db.prepare(`SELECT 1 FROM pending_blob_cleanup WHERE ${where}`).all(...values);
      const repoExists = repoKey !== undefined &&
        this.db.prepare("SELECT 1 FROM mods WHERE key = ?").get(repoKey) !== undefined;
      if (!rows.length && !repoExists && !pending.length) {
        this.db.exec("ROLLBACK");
        return false;
      }
      this.db.prepare(`DELETE FROM releases WHERE ${where}`).run(...values);
      for (const digest of new Set(rows.map((row) => row.sha256))) this.invalidateLookup(digest);
      const imageCleanup = new Map<string, { mod: string; tag: string; mod_id: string }>();
      for (const row of rows) {
        const images = this.db.prepare(`SELECT sha256 FROM release_images
          WHERE mod = ? AND tag = ? AND mod_id = ? AND variant_sha256 = ?`)
          .all(row.mod, row.tag, row.mod_id, row.sha256) as unknown as { sha256: string }[];
        for (const image of images)
          imageCleanup.set(image.sha256, row);
        this.db.prepare(`DELETE FROM release_images
          WHERE mod = ? AND tag = ? AND mod_id = ? AND variant_sha256 = ?`)
          .run(row.mod, row.tag, row.mod_id, row.sha256);
      }
      for (const { mod, tag } of new Map(rows.map((row) => [`${row.mod}\0${row.tag}`, row])).values())
        this.db.prepare(`DELETE FROM release_pins WHERE mod = ? AND tag = ?
          AND NOT EXISTS (SELECT 1 FROM releases WHERE mod = ? AND tag = ?)`)
          .run(mod, tag, mod, tag);
      for (const row of new Map(rows.map((r) => [r.sha256, r])).values()) {
        if (!this.db.prepare("SELECT 1 FROM releases WHERE sha256 = ? LIMIT 1").get(row.sha256) &&
            !this.db.prepare("SELECT 1 FROM release_images WHERE sha256 = ? LIMIT 1").get(row.sha256))
          this.db.prepare(`INSERT OR IGNORE INTO pending_blob_cleanup (mod, tag, mod_id, sha256)
            VALUES (?, ?, ?, ?)`).run(row.mod, row.tag, row.mod_id, row.sha256);
      }
      for (const [digest, owner] of imageCleanup) {
        if (!this.db.prepare("SELECT 1 FROM releases WHERE sha256 = ? LIMIT 1").get(digest) &&
            !this.db.prepare("SELECT 1 FROM release_images WHERE sha256 = ? LIMIT 1").get(digest))
          this.db.prepare(`INSERT OR IGNORE INTO pending_blob_cleanup (mod, tag, mod_id, sha256)
            VALUES (?, ?, ?, ?)`).run(owner.mod, owner.tag, owner.mod_id, digest);
      }
      if (repoKey !== undefined) this.db.prepare("DELETE FROM mods WHERE key = ?").run(repoKey);
      this.db.exec("COMMIT");
    } catch (error) {
      this.db.exec("ROLLBACK");
      throw error;
    }
    this.cleanupPending(where, values);
    for (const owner of owners)
      this.cleanupPending("mod = ? AND tag = ? AND mod_id = ?", [owner.mod, owner.tag, owner.mod_id]);
    return true;
  }

  private cleanupPending(where: string, values: (string | number)[]) {
    const pending = this.db.prepare(`SELECT mod, tag, mod_id, sha256
      FROM pending_blob_cleanup WHERE ${where}`).all(...values) as unknown as
      { mod: string; tag: string; mod_id: string; sha256: string }[];
    for (const item of pending) {
      this.db.exec("BEGIN IMMEDIATE");
      try {
        const artifactExists = this.db.prepare("SELECT 1 FROM releases WHERE sha256 = ? LIMIT 1").get(item.sha256) !== undefined;
        const imageExists = this.db.prepare("SELECT 1 FROM release_images WHERE sha256 = ? LIMIT 1").get(item.sha256) !== undefined;
        if (artifactExists) {
          this.db.prepare(`DELETE FROM pending_blob_cleanup
            WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?`)
            .run(item.mod, item.tag, item.mod_id, item.sha256);
          this.db.exec("COMMIT");
          continue;
        }
        const ids = this.bundleIds(item.sha256);
        this.db.prepare("DELETE FROM bundles WHERE digest = ?").run(item.sha256);
        this.db.prepare("DELETE FROM checks WHERE digest = ?").run(item.sha256);
        for (const id of ids) {
          if (!this.db.prepare("SELECT 1 FROM bundles WHERE id = ? LIMIT 1").get(id))
            rmSync(join(this.dir, "bundles", id), { force: true });
        }
        if (!imageExists) rmSync(join(this.dir, "sha256", item.sha256), { force: true });
        this.db.prepare(`DELETE FROM pending_blob_cleanup
          WHERE mod = ? AND tag = ? AND mod_id = ? AND sha256 = ?`)
          .run(item.mod, item.tag, item.mod_id, item.sha256);
        this.db.exec("COMMIT");
        this.verifiedBlobs.delete(item.sha256);
      } catch (error) {
        this.db.exec("ROLLBACK");
        throw error;
      }
    }
  }

  private removeUnreferencedBundles(ids: string[]) {
    for (const id of ids) {
      if (!this.db.prepare("SELECT 1 FROM bundles WHERE id = ? LIMIT 1").get(id))
        rmSync(join(this.dir, "bundles", id), { force: true });
    }
  }

  bundleGithubId(digest: string, id: string): number | null {
    const row = this.db.prepare("SELECT github_id FROM bundles WHERE digest = ? AND id = ?").get(digest, id) as unknown as { github_id: number | null } | undefined;
    return row?.github_id ?? null;
  }
  allBundles(): { digest: string; id: string }[] {
    return this.db.prepare("SELECT digest, id FROM bundles ORDER BY digest, id").all() as unknown as { digest: string; id: string }[];
  }
  bundleIds(digest: string): string[] {
    return (this.db.prepare("SELECT id FROM bundles WHERE digest = ? ORDER BY id").all(digest) as unknown as { id: string }[]).map((r) => r.id);
  }
  addBundles(digest: string, items: { id: string; text: string; githubId?: number }[]) {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      this.addBundlesLocked(digest, items);
      this.db.exec("COMMIT");
    } catch (error) { this.db.exec("ROLLBACK"); throw error; }
  }
  private addBundlesLocked(digest: string, items: { id: string; text: string; githubId?: number }[]) {
    for (const { id, text, githubId } of items) {
      this.writeAtomic(join(this.dir, "bundles", id), text);
      this.db.prepare(`INSERT INTO bundles (digest, id, github_id) VALUES (?, ?, ?)
        ON CONFLICT(digest, id) DO UPDATE SET github_id = COALESCE(bundles.github_id, excluded.github_id)`)
        .run(digest, id, githubId ?? null);
    }
  }
  private lookupGeneration(digest: string): number {
    const row = this.db.prepare("SELECT generation FROM lookup_generations WHERE digest = ?").get(digest) as
      { generation: number } | undefined;
    return row?.generation ?? 0;
  }
  releaseLookupGeneration(key: string, tag: string, digest: string): number | undefined {
    const row = this.db.prepare(`SELECT COALESCE(
      (SELECT generation FROM lookup_generations WHERE digest = ?), 0) AS generation
      WHERE EXISTS (SELECT 1 FROM releases WHERE mod = ? AND tag = ? AND sha256 = ?)`)
      .get(digest, key, tag, digest) as { generation: number } | undefined;
    return row?.generation;
  }
  private invalidateLookup(digest: string) {
    this.db.prepare(`INSERT INTO lookup_generations (digest, generation) VALUES (?, 1)
      ON CONFLICT(digest) DO UPDATE SET generation = generation + 1`).run(digest);
  }
  finishLookup(
    digest: string, generation: number, items: { id: string; text: string; githubId?: number }[], at: string, error: string | null,
  ) {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      if (this.lookupGeneration(digest) !== generation) {
        this.db.exec("COMMIT");
        return false;
      }
      this.addBundlesLocked(digest, items);
      this.setCheck(digest, at, error);
      this.db.exec("COMMIT");
      return true;
    } catch (cause) { this.db.exec("ROLLBACK"); throw cause; }
  }
  readBundle(id: string): unknown {
    return JSON.parse(readFileSync(join(this.dir, "bundles", id), "utf8"));
  }
  check(digest: string): CheckRow | undefined {
    return this.db.prepare("SELECT checked_at, error FROM checks WHERE digest = ?").get(digest) as unknown as CheckRow | undefined;
  }
  setCheck(digest: string, at: string, error: string | null) {
    this.db.prepare(`INSERT INTO checks (digest, checked_at, error) VALUES (?, ?, ?)
      ON CONFLICT(digest) DO UPDATE SET checked_at = excluded.checked_at, error = excluded.error`).run(digest, at, error);
  }

  private writeAtomic(path: string, data: string | Uint8Array) {
    const tmp = `${path}.${process.pid}.${randomBytes(6).toString("hex")}.tmp`;
    try { writeFileSync(tmp, data); renameSync(tmp, path); }
    catch (error) { rmSync(tmp, { force: true }); throw error; }
  }
  stageBlob(digest: string, bytes: Uint8Array): string {
    if (!HEX.test(digest)) throw new Error("invalid digest");
    const path = join(this.dir, "sha256", `${digest}.${process.pid}.${randomBytes(6).toString("hex")}.stage`);
    const fd = openSync(path, "wx");
    try { writeFileSync(fd, bytes); }
    catch (error) {
      try { closeSync(fd); } finally { rmSync(path, { force: true }); }
      throw error;
    }
    closeSync(fd);
    return path;
  }
  private commitStagedBlob(digest: string, stagedPath: string) {
    if (!HEX.test(digest)) throw new Error("invalid digest");
    this.verifiedBlobs.delete(digest);
    renameSync(stagedPath, join(this.dir, "sha256", digest));
  }
  discardStagedBlob(stagedPath: string) { rmSync(stagedPath, { force: true }); }
  writeBlob(digest: string, bytes: Uint8Array) {
    if (!HEX.test(digest)) throw new Error("invalid digest");
    this.verifiedBlobs.delete(digest);
    this.writeAtomic(join(this.dir, "sha256", digest), bytes);
  }
  repairBlob(digest: string, bytes: Uint8Array): boolean {
    this.db.exec("BEGIN IMMEDIATE");
    try {
      if (!this.db.prepare("SELECT 1 FROM releases WHERE sha256 = ? LIMIT 1").get(digest)) {
        this.db.exec("COMMIT");
        return false;
      }
      this.writeBlob(digest, bytes);
      this.db.exec("COMMIT");
      return true;
    } catch (error) { this.db.exec("ROLLBACK"); throw error; }
  }
  /** Caller owns the verified descriptor; unchanged immutable blobs need no re-hash. */
  async openBlob(digest: string): Promise<FileHandle | undefined> {
    if (!HEX.test(digest)) throw new Error("invalid digest");
    let file: FileHandle;
    try { file = await open(join(this.dir, "sha256", digest), "r"); }
    catch (error) {
      if (error instanceof Error && "code" in error && error.code === "ENOENT") {
        this.verifiedBlobs.delete(digest);
        return undefined;
      }
      throw error;
    }
    let verified = false;
    try {
      const stamp = async () => {
        const s = await file.stat({ bigint: true });
        return `${s.dev}:${s.ino}:${s.size}:${s.mtimeNs}:${s.ctimeNs}`;
      };
      const before = await stamp();
      if (this.verifiedBlobs.get(digest) !== before) {
        this.verifiedBlobs.delete(digest);
        const hash = createHash("sha256");
        for await (const chunk of file.createReadStream({ autoClose: false }))
          hash.update(chunk);
        if (hash.digest("hex") !== digest || await stamp() !== before) return undefined;
        this.verifiedBlobs.set(digest, before);
      }
      verified = true;
      return file;
    } finally { if (!verified) await file.close(); }
  }
}

export { sha256 };
