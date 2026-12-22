import type { SigstoreBundle } from "./mod/attestation.ts";

/** Public-good Sigstore services. */
export const SIGSTORE = {
  fulcio: "https://fulcio.sigstore.dev",
  rekor: "https://rekor.sigstore.dev",
  oidcIssuer: "https://oauth2.sigstore.dev/auth",
  oidcClientId: "sigstore",
  /** Dex's connector ids on the public instance: each is named by the issuer URL it federates */
  connectors: {
    github: "https://github.com/login/oauth",
    google: "https://accounts.google.com",
    microsoft: "https://login.microsoftonline.com",
  },
} as const;

const PAYLOAD_TYPE = "application/vnd.in-toto+json";
const text = new TextEncoder();

const toBase64 = (bytes: Uint8Array) => btoa(String.fromCharCode(...bytes));
const fromBase64 = (value: string) => Uint8Array.from(atob(value), (c) => c.charCodeAt(0));
const fromHex = (value: string) => Uint8Array.from(value.match(/../g) ?? [], (byte) => parseInt(byte, 16));
const hexToBase64 = (value: string) => toBase64(fromHex(value));

const object = (value: unknown): value is Record<string, unknown> =>
  !!value && typeof value === "object" && !Array.isArray(value);

/** Claims of an OIDC ID token; Fulcio checks the signature, this is only to read who it names. */
export function tokenClaims(token: string): Record<string, unknown> {
  const part = token.split(".")[1];
  if (token.split(".").length !== 3 || !part) throw new Error("the identity token is not a JWT");
  let claims: unknown;
  try {
    const bytes = fromBase64(part.replace(/-/g, "+").replace(/_/g, "/").padEnd(Math.ceil(part.length / 4) * 4, "="));
    claims = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(bytes));
  } catch { throw new Error("the identity token is not a JWT"); }
  if (!object(claims)) throw new Error("the identity token is not a JWT");
  return claims;
}

/** What Fulcio binds the certificate to: the email of the account, else the token's subject. */
export function tokenSubject(token: string): string {
  const claims = tokenClaims(token);
  if (typeof claims.email === "string" && claims.email) {
    if (claims.email_verified === false || claims.email_verified === "false") throw new Error("the account's email address is not verified");
    return claims.email;
  }
  if (typeof claims.sub === "string" && claims.sub) return claims.sub;
  throw new Error("the identity token names no subject");
}

/** WebCrypto signs ECDSA as r||s; Sigstore wants the DER SEQUENCE of two INTEGERs. */
export function rawToDerSignature(raw: Uint8Array): Uint8Array {
  const half = raw.length / 2;
  const integer = (bytes: Uint8Array) => {
    let start = 0;
    while (start < bytes.length - 1 && bytes[start] === 0) start++;
    const value = bytes.subarray(start);
    return value[0] & 0x80 ? [0x02, value.length + 1, 0, ...value] : [0x02, value.length, ...value];
  };
  const body = [...integer(raw.subarray(0, half)), ...integer(raw.subarray(half))];
  return Uint8Array.from([0x30, body.length, ...body]);
}

const pem = (label: string, der: Uint8Array) =>
  `-----BEGIN ${label}-----\n${toBase64(der).replace(/(.{64})/g, "$1\n").replace(/\n$/, "")}\n-----END ${label}-----\n`;

const pemBody = (value: string) => value.replace(/-----[A-Z ]+-----|\s/g, "");

export interface SigningOptions {
  fetch?: typeof fetch;
  fulcio?: string;
  rekor?: string;
}

async function post(fetcher: typeof fetch, url: string, body: unknown, what: string): Promise<Response> {
  let response: Response;
  try {
    response = await fetcher(url, {
      method: "POST", redirect: "error", headers: { "content-type": "application/json", accept: "application/json" },
      body: JSON.stringify(body), signal: AbortSignal.timeout(60_000),
    });
  } catch (error) {
    throw new Error(`cannot reach ${what}: ${error instanceof Error ? error.message : String(error)}`, { cause: error });
  }
  return response;
}

async function failure(response: Response, what: string): Promise<Error> {
  const detail = (await response.text().catch(() => "")).slice(0, 300);
  return new Error(`${what} answered HTTP ${response.status}${detail ? `: ${detail}` : ""}`);
}

/** The signing certificate (PEM) Fulcio issues for `publicKey`, bound to the identity in `token`. */
async function requestCertificate(
  fetcher: typeof fetch, fulcio: string, token: string, publicKey: string, proof: Uint8Array,
): Promise<string> {
  const response = await post(fetcher, `${fulcio}/api/v2/signingCert`, {
    credentials: { oidcIdentityToken: token },
    publicKeyRequest: { publicKey: { algorithm: "ECDSA", content: publicKey }, proofOfPossession: toBase64(proof) },
  }, "Fulcio");
  if (!response.ok) throw await failure(response, "Fulcio");
  const body: unknown = await response.json();
  const issued = object(body) ? (body.signedCertificateEmbeddedSct ?? body.signedCertificateDetachedSct) : undefined;
  const chain = object(issued) && object(issued.chain) && Array.isArray(issued.chain.certificates) ? issued.chain.certificates : undefined;
  if (typeof chain?.[0] !== "string") throw new Error("Fulcio returned no certificate");
  return chain[0];
}

interface LogEntry {
  body: string;
  integratedTime: number;
  logID: string;
  logIndex: number;
  verification?: { signedEntryTimestamp?: string; inclusionProof?: Record<string, unknown> };
}

/** Add the signed envelope to the Rekor transparency log; an entry that is already there is read back. */
async function logEntry(fetcher: typeof fetch, rekor: string, envelope: object, certificate: string): Promise<LogEntry> {
  const response = await post(fetcher, `${rekor}/api/v1/log/entries`, {
    apiVersion: "0.0.1", kind: "dsse",
    spec: { proposedContent: { envelope: JSON.stringify(envelope), verifiers: [toBase64(text.encode(certificate))] } },
  }, "Rekor");
  let found = response;
  if (response.status === 409) {
    const location = response.headers.get("location");
    if (!location) throw new Error("Rekor reported a duplicate entry without saying where");
    found = await fetcher(new URL(location, rekor).href, { redirect: "error", signal: AbortSignal.timeout(60_000) });
  }
  if (!found.ok) throw await failure(found, "Rekor");
  const value: unknown = await found.json();
  const entry = object(value) ? Object.values(value)[0] : undefined;
  if (!object(entry) || typeof entry.body !== "string" || typeof entry.logID !== "string" ||
      !Number.isSafeInteger(entry.integratedTime) || !Number.isSafeInteger(entry.logIndex))
    throw new Error("Rekor returned an invalid log entry");
  return entry as unknown as LogEntry;
}

function inclusionProof(proof: Record<string, unknown> | undefined) {
  if (!proof || typeof proof.rootHash !== "string" || !Array.isArray(proof.hashes) || typeof proof.checkpoint !== "string") return undefined;
  return {
    logIndex: String(proof.logIndex), rootHash: hexToBase64(proof.rootHash), treeSize: String(proof.treeSize),
    hashes: proof.hashes.map((hash) => hexToBase64(String(hash))), checkpoint: { envelope: proof.checkpoint },
  };
}

/**
 * Sign an in-toto statement the way `cosign attest-blob` does without a key: an ephemeral key, a
 * short-lived Fulcio certificate for the identity in the OIDC token, the DSSE signature and a Rekor
 * entry. The result is a Sigstore bundle that `verifyAttestation` checks against the public-good root.
 */
export async function signStatement(statement: object, identityToken: string, options: SigningOptions = {}): Promise<SigstoreBundle> {
  const fetcher = options.fetch ?? fetch;
  const key = await crypto.subtle.generateKey({ name: "ECDSA", namedCurve: "P-256" }, true, ["sign"]);
  const sign = async (data: Uint8Array) => rawToDerSignature(new Uint8Array(
    await crypto.subtle.sign({ name: "ECDSA", hash: "SHA-256" }, key.privateKey, data as BufferSource)));

  const publicKey = pem("PUBLIC KEY", new Uint8Array(await crypto.subtle.exportKey("spki", key.publicKey)));
  const certificate = await requestCertificate(
    fetcher, options.fulcio ?? SIGSTORE.fulcio, identityToken, publicKey, await sign(text.encode(tokenSubject(identityToken))));

  const payload = text.encode(JSON.stringify(statement));
  const pae = new Uint8Array([...text.encode(`DSSEv1 ${PAYLOAD_TYPE.length} ${PAYLOAD_TYPE} ${payload.length} `), ...payload]);
  const envelope = { payloadType: PAYLOAD_TYPE, payload: toBase64(payload), signatures: [{ sig: toBase64(await sign(pae)) }] };

  const entry = await logEntry(fetcher, options.rekor ?? SIGSTORE.rekor, envelope, certificate);
  const proof = inclusionProof(entry.verification?.inclusionProof);
  return {
    mediaType: "application/vnd.dev.sigstore.bundle.v0.3+json",
    verificationMaterial: {
      certificate: { rawBytes: pemBody(certificate) },
      tlogEntries: [{
        logIndex: String(entry.logIndex), logId: { keyId: hexToBase64(entry.logID) },
        kindVersion: { kind: "dsse", version: "0.0.1" }, integratedTime: String(entry.integratedTime),
        ...(entry.verification?.signedEntryTimestamp ? { inclusionPromise: { signedEntryTimestamp: entry.verification.signedEntryTimestamp } } : {}),
        ...(proof ? { inclusionProof: proof } : {}),
        canonicalizedBody: entry.body,
      }],
    },
    dsseEnvelope: envelope,
  };
}

/** An in-toto statement for one archive. */
export function archiveStatement(
  archive: { name: string; sha256: string }, predicateType: string, predicate: object,
): { _type: string; subject: { name: string; digest: { sha256: string } }[]; predicateType: string; predicate: object } {
  return {
    _type: "https://in-toto.io/Statement/v1",
    subject: [{ name: archive.name, digest: { sha256: archive.sha256 } }], predicateType, predicate,
  };
}

/** A maintainer's statement that they reviewed and vouch for a mod release. */
export const VOUCH_PREDICATE = "https://tinkerglass.org/attestation/vouch/v1";
