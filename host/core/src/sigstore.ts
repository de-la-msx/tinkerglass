import { FULCIO_INTERMEDIATE, FULCIO_ROOT, REKOR_PUBLIC_KEY } from "./sigstore-root.ts";

export interface AttestationIdentity {
  /** Fulcio certificate subject alternative name, e.g. the reusable workflow ref */
  subject?: string;
  issuer?: string;
  /** Build Signer URI and digest: the (reusable) workflow that signed */
  signer?: string;
  signerDigest?: string;
  repository?: string;
  repositoryDigest?: string;
  visibility?: string;
  ref?: string;
  trigger?: string;
  runner?: string;
  runUrl?: string;
}

export interface AttestationVerdict {
  verified: boolean;
  /** why verification failed or was not possible */
  error?: string;
  identity?: AttestationIdentity;
  /** transparency log time of the signature */
  signedAt?: Date;
  /** Rekor log index of the signature's entry */
  logIndex?: number;
}

/** Who must have signed: a valid signature by anyone else (any GitHub account can get a certificate) is rejected. */
export interface AttestationExpectation {
  issuer?: string;
  /** source repository URL the signing workflow ran in */
  repository?: string;
  /** git ref the workflow ran for, e.g. refs/tags/v1.0.0 */
  ref?: string;
}

export const GITHUB_ACTIONS_ISSUER = "https://token.actions.githubusercontent.com";

export interface AttestationStatement {
  type?: string;
  predicateType?: string;
  subjects: { name?: string; sha256?: string }[];
  predicate?: unknown;
}

const object = (value: unknown): value is Record<string, unknown> =>
  !!value && typeof value === "object" && !Array.isArray(value);
const text = new TextEncoder();
const b64 = (value: string) => Uint8Array.from(atob(value.replace(/-/g, "+").replace(/_/g, "/")), (c) => c.charCodeAt(0));
const hex = (bytes: Uint8Array) => [...bytes].map((b) => b.toString(16).padStart(2, "0")).join("");
const sha256 = async (bytes: Uint8Array) => new Uint8Array(await crypto.subtle.digest("SHA-256", bytes as BufferSource));
const same = (a: Uint8Array, b: Uint8Array) => a.length === b.length && a.every((v, i) => v === b[i]);

export function decodeStatement(bundle: unknown): AttestationStatement {
  if (!object(bundle) || !object(bundle.dsseEnvelope) || typeof bundle.dsseEnvelope.payload !== "string")
    throw new Error("invalid Sigstore bundle");
  const body: unknown = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(b64(bundle.dsseEnvelope.payload)));
  if (!object(body)) throw new Error("invalid attestation statement");
  const subjects = (Array.isArray(body.subject) ? body.subject : []).filter(object).map((subject) => ({
    ...(typeof subject.name === "string" ? { name: subject.name } : {}),
    ...(object(subject.digest) && typeof subject.digest.sha256 === "string" ? { sha256: subject.digest.sha256 } : {}),
  }));
  return {
    ...(typeof body._type === "string" ? { type: body._type } : {}),
    ...(typeof body.predicateType === "string" ? { predicateType: body.predicateType } : {}),
    subjects, predicate: body.predicate,
  };
}

// Minimal DER reader: enough for X.509 certificates and ECDSA signatures.
interface Der { tag: number; start: number; end: number; raw: Uint8Array; value: Uint8Array }

function der(buf: Uint8Array, offset = 0): Der {
  const tag = buf[offset];
  let length = buf[offset + 1], start = offset + 2;
  if (length === undefined) throw new Error("truncated DER");
  if (length & 0x80) {
    const count = length & 0x7f;
    if (count === 0 || count > 4) throw new Error("unsupported DER length");
    length = 0;
    for (let i = 0; i < count; i++) length = length * 256 + buf[start++];
  }
  const end = start + length;
  if (end > buf.length) throw new Error("truncated DER");
  return { tag, start, end, raw: buf.subarray(offset, end), value: buf.subarray(start, end) };
}

function children(node: Der): Der[] {
  const out: Der[] = [];
  for (let at = 0; at < node.value.length;) {
    const child = der(node.value, at);
    out.push(child);
    at = child.end;
  }
  return out;
}

function oid(node: Der): string {
  const [first, ...rest] = node.value;
  const parts = [Math.floor(first / 40), first % 40];
  let acc = 0;
  for (const byte of rest) {
    acc = acc * 128 + (byte & 0x7f);
    if (!(byte & 0x80)) { parts.push(acc); acc = 0; }
  }
  return parts.join(".");
}

function time(node: Der): Date {
  const s = new TextDecoder().decode(node.value);
  const m = node.tag === 0x17 ? /^(\d\d)(\d\d)(\d\d)(\d\d)(\d\d)(\d\d)Z$/.exec(s) : /^(\d{4})(\d\d)(\d\d)(\d\d)(\d\d)(\d\d)Z$/.exec(s);
  if (!m) throw new Error("invalid certificate time");
  const year = node.tag === 0x17 ? (Number(m[1]) >= 50 ? 1900 : 2000) + Number(m[1]) : Number(m[1]);
  return new Date(Date.UTC(year, Number(m[2]) - 1, Number(m[3]), Number(m[4]), Number(m[5]), Number(m[6])));
}

const CURVES: Record<string, { name: string; size: number }> = {
  "1.2.840.10045.3.1.7": { name: "P-256", size: 32 },
  "1.3.132.0.34": { name: "P-384", size: 48 },
};
const HASHES: Record<string, string> = { "1.2.840.10045.4.3.2": "SHA-256", "1.2.840.10045.4.3.3": "SHA-384" };

interface Certificate {
  tbs: Uint8Array; spki: Uint8Array; curve: { name: string; size: number }; hash: string; signature: Uint8Array;
  notBefore: Date; notAfter: Date; extensions: Map<string, Uint8Array>; issuer: Uint8Array; subjectName: Uint8Array;
}

function certificate(bytes: Uint8Array): Certificate {
  const cert = children(der(bytes));
  if (cert.length !== 3) throw new Error("invalid certificate");
  const tbs = children(cert[0]);
  const at = tbs[0].tag === 0xa0 ? 1 : 0;
  const algorithm = HASHES[oid(children(cert[1])[0])];
  const validity = children(tbs[at + 3]);
  const spki = tbs[at + 5];
  const curve = CURVES[oid(children(children(spki)[0])[1])];
  if (!algorithm || !curve) throw new Error("unsupported certificate algorithm");
  const extensions = new Map<string, Uint8Array>();
  const ext = tbs.find((node) => node.tag === 0xa3);
  if (ext) for (const item of children(children(ext)[0])) {
    const parts = children(item);
    extensions.set(oid(parts[0]), parts[parts.length - 1].value);
  }
  return {
    tbs: cert[0].raw, spki: spki.raw, curve, hash: algorithm, signature: cert[2].value.subarray(1),
    notBefore: time(validity[0]), notAfter: time(validity[1]), extensions, issuer: tbs[at + 2].raw, subjectName: tbs[at + 4].raw,
  };
}

function rawSignature(sig: Uint8Array, size: number): Uint8Array {
  const [r, s] = children(der(sig));
  const out = new Uint8Array(size * 2);
  for (const [i, part] of [r, s].entries()) {
    let value = part.value;
    while (value.length > size && value[0] === 0) value = value.subarray(1);
    if (value.length > size) throw new Error("invalid ECDSA signature");
    out.set(value, i * size + size - value.length);
  }
  return out;
}

async function verifySignature(spki: Uint8Array, curve: { name: string; size: number }, hash: string, signature: Uint8Array, data: Uint8Array) {
  const key = await crypto.subtle.importKey("spki", spki as BufferSource, { name: "ECDSA", namedCurve: curve.name }, false, ["verify"]);
  return crypto.subtle.verify({ name: "ECDSA", hash }, key, rawSignature(signature, curve.size) as BufferSource, data as BufferSource);
}

async function verifiedBy(cert: Certificate, issuer: Certificate): Promise<boolean> {
  return same(cert.issuer, issuer.subjectName) && await verifySignature(issuer.spki, issuer.curve, cert.hash, cert.signature, cert.tbs);
}

function extensionText(value: Uint8Array | undefined): string | undefined {
  if (!value) return undefined;
  const bytes = value[0] === 0x0c ? der(value).value : value;
  return new TextDecoder().decode(bytes);
}

function identity(cert: Certificate): AttestationIdentity {
  const fulcio = (n: number) => extensionText(cert.extensions.get(`1.3.6.1.4.1.57264.1.${n}`));
  const san = cert.extensions.get("2.5.29.17");
  let subject: string | undefined;
  if (san) for (const name of children(der(san))) if (name.tag === 0x86 || name.tag === 0x81) subject = new TextDecoder().decode(name.value);
  const out: AttestationIdentity = {
    subject, issuer: fulcio(8) ?? fulcio(1), signer: fulcio(9), signerDigest: fulcio(10),
    repository: fulcio(12), repositoryDigest: fulcio(13), visibility: fulcio(22), ref: fulcio(14),
    trigger: fulcio(20) ?? fulcio(2), runner: fulcio(11), runUrl: fulcio(21),
  };
  return Object.fromEntries(Object.entries(out).filter(([, value]) => value !== undefined));
}

const ROOT = b64(FULCIO_ROOT), INTERMEDIATE = b64(FULCIO_INTERMEDIATE);

/**
 * Verify a Sigstore bundle against the public-good trust root: the DSSE signature with the Fulcio
 * certificate, the certificate chain, and the Rekor signed entry timestamp that proves the signature
 * was made while the short-lived certificate was valid. The bundle must attest the given digest.
 */
export async function verifyAttestation(bundle: unknown, digest: string, expect?: AttestationExpectation): Promise<AttestationVerdict> {
  try {
    const verdict = await verify(bundle, digest);
    const problem = expect && mismatch(verdict.identity ?? {}, expect);
    return problem ? { ...verdict, verified: false, error: problem } : verdict;
  } catch (error) {
    return { verified: false, error: error instanceof Error ? error.message : String(error) };
  }
}

const repoKey = (url: string | undefined) => url?.toLowerCase().replace(/\/$/, "").replace(/\.git$/, "");

function mismatch(identity: AttestationIdentity, expect: AttestationExpectation): string | undefined {
  if (expect.issuer !== undefined && identity.issuer !== expect.issuer)
    return `signed through ${identity.issuer ?? "an unknown identity provider"}, expected ${expect.issuer}`;
  if (expect.repository !== undefined && repoKey(identity.repository) !== repoKey(expect.repository))
    return `signed for ${identity.repository ?? "an unknown repository"}, not ${expect.repository}`;
  if (expect.ref !== undefined && identity.ref !== expect.ref)
    return `signed for ${identity.ref ?? "an unknown ref"}, not ${expect.ref}`;
  return undefined;
}

async function verify(bundle: unknown, digest: string): Promise<AttestationVerdict> {
  if (!object(bundle) || !object(bundle.verificationMaterial) || !object(bundle.dsseEnvelope)) throw new Error("invalid Sigstore bundle");
  const material = bundle.verificationMaterial, envelope = bundle.dsseEnvelope;
  const chain = object(material.x509CertificateChain) && Array.isArray(material.x509CertificateChain.certificates)
    ? material.x509CertificateChain.certificates : undefined;
  const leafRaw = object(material.certificate) ? material.certificate.rawBytes : object(chain?.[0]) ? chain[0].rawBytes : undefined;
  if (typeof leafRaw !== "string") throw new Error("bundle has no signing certificate (public-key bundles are not supported)");
  if (!statementHasDigest(decodeStatement(bundle), digest)) throw new Error("attestation does not cover this archive");
  const leaf = certificate(b64(leafRaw));
  const intermediate = certificate(INTERMEDIATE), root = certificate(ROOT);
  if (!await verifiedBy(leaf, intermediate)) throw new Error("certificate was not issued by the Sigstore public-good CA");
  if (!await verifiedBy(intermediate, root) || !await verifiedBy(root, root)) throw new Error("Sigstore trust root mismatch");

  const payloadType = envelope.payloadType, payload = envelope.payload, signatures = envelope.signatures;
  if (typeof payloadType !== "string" || typeof payload !== "string" || !Array.isArray(signatures) || !object(signatures[0]) ||
      typeof signatures[0].sig !== "string") throw new Error("invalid DSSE envelope");
  const payloadBytes = b64(payload);
  const pae = new Uint8Array([
    ...text.encode(`DSSEv1 ${text.encode(payloadType).length} ${payloadType} ${payloadBytes.length} `), ...payloadBytes,
  ]);
  if (!await verifySignature(leaf.spki, leaf.curve, leaf.curve.size === 32 ? "SHA-256" : "SHA-384", b64(signatures[0].sig), pae)) throw new Error("signature does not match the certificate");

  const entries = material.tlogEntries;
  const entry = Array.isArray(entries) ? entries[0] : undefined;
  if (!object(entry) || !object(entry.logId) || typeof entry.logId.keyId !== "string" || typeof entry.canonicalizedBody !== "string" ||
      !object(entry.inclusionPromise) || typeof entry.inclusionPromise.signedEntryTimestamp !== "string")
    throw new Error("no verifiable transparency log entry (only Rekor v1 signed entry timestamps are supported)");
  const rekor = b64(REKOR_PUBLIC_KEY);
  if (!same(b64(entry.logId.keyId), await sha256(rekor))) throw new Error("transparency log is not the Sigstore public-good Rekor");
  const integrated = Number(entry.integratedTime), index = Number(entry.logIndex);
  if (!Number.isSafeInteger(integrated) || !Number.isSafeInteger(index)) throw new Error("invalid transparency log entry");
  const set = text.encode(`{"body":${JSON.stringify(entry.canonicalizedBody)},"integratedTime":${integrated},"logID":"${hex(b64(entry.logId.keyId))}","logIndex":${index}}`);
  if (!await verifySignature(rekor, CURVES["1.2.840.10045.3.1.7"], "SHA-256", b64(entry.inclusionPromise.signedEntryTimestamp), set))
    throw new Error("transparency log entry signature is invalid");
  const logged: unknown = JSON.parse(new TextDecoder().decode(b64(entry.canonicalizedBody)));
  const spec = object(logged) && logged.kind === "dsse" && object(logged.spec) ? logged.spec : undefined;
  if (!spec || !object(spec.payloadHash) || spec.payloadHash.value !== hex(await sha256(payloadBytes)))
    throw new Error("transparency log entry does not match the attestation");

  const signedAt = new Date(integrated * 1000);
  for (const cert of [leaf, intermediate, root])
    if (signedAt < cert.notBefore || signedAt > cert.notAfter) throw new Error("certificate was not valid when the entry was logged");
  return { verified: true, identity: identity(leaf), signedAt, logIndex: index };
}

function statementHasDigest(statement: AttestationStatement, digest: string): boolean {
  return statement.subjects.some((subject) => subject.sha256 === digest);
}
