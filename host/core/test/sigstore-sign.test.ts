import assert from "node:assert/strict";
import { createPublicKey, verify } from "node:crypto";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import { parseAttestationBundle } from "../src/mod/attestation.ts";
import { archiveStatement, rawToDerSignature, SIGSTORE, signStatement, tokenSubject, VOUCH_PREDICATE } from "../src/sigstore-sign.ts";

const b64url = (value: object) => Buffer.from(JSON.stringify(value)).toString("base64url");
const token = (claims: object) => `${b64url({ alg: "RS256" })}.${b64url(claims)}.signature`;
const digest = "a".repeat(64);
const CERTIFICATE = "-----BEGIN CERTIFICATE-----\nAAECAw==\n-----END CERTIFICATE-----\n";

test("the token's subject is the email, else the subject, and an unverified email is refused", () => {
  assert.equal(tokenSubject(token({ email: "me@example.com", email_verified: true, sub: "x" })), "me@example.com");
  assert.equal(tokenSubject(token({ sub: "repo:o/r" })), "repo:o/r");
  assert.throws(() => tokenSubject(token({ email: "me@example.com", email_verified: false })), /not verified/);
  assert.throws(() => tokenSubject(token({ email: "me@example.com", email_verified: "false" })), /not verified/);
  assert.equal(tokenSubject(token({ email: "me@example.com", email_verified: "true" })), "me@example.com");
  assert.deepEqual(SIGSTORE.connectors, {
    github: "https://github.com/login/oauth", google: "https://accounts.google.com", microsoft: "https://login.microsoftonline.com",
  }, "Dex on oauth2.sigstore.dev names its connectors by their issuer URLs");
  assert.throws(() => tokenSubject(token({})), /no subject/);
  assert.throws(() => tokenSubject("not-a-jwt"), /not a JWT/);
});

test("raw ECDSA signatures become DER with minimal integers and a sign byte where the high bit is set", () => {
  const raw = new Uint8Array(64);
  raw[31] = 0x01;
  raw[32] = 0x80;
  raw[63] = 0x02;
  const der = rawToDerSignature(raw);
  assert.deepEqual([...der.subarray(0, 9)], [0x30, 0x26, 0x02, 0x01, 0x01, 0x02, 0x21, 0x00, 0x80]);
  assert.equal(der.length, 0x26 + 2);
  assert.equal(der[der.length - 1], 0x02);
});

test("a statement is signed with an ephemeral key bound to the token's identity and logged in Rekor", async () => {
  const requests: { url: string; body: any }[] = [];
  const identity = token({ email: "me@example.com", email_verified: true });
  const fetcher: typeof fetch = async (input, init) => {
    const url = String(input);
    const body = JSON.parse(String(init?.body));
    requests.push({ url, body });
    if (url === "https://fulcio.test/api/v2/signingCert")
      return Response.json({ signedCertificateEmbeddedSct: { chain: { certificates: [CERTIFICATE, "intermediate"] } } });
    if (url === "https://rekor.test/api/v1/log/entries")
      return Response.json({ "uuid-1": {
        body: Buffer.from('{"kind":"dsse"}').toString("base64"), integratedTime: 1700000000, logID: "ab".repeat(32), logIndex: 42,
        verification: { signedEntryTimestamp: "c2V0", inclusionProof: {
          logIndex: 42, rootHash: "cd".repeat(32), treeSize: 43, hashes: ["ef".repeat(32)], checkpoint: "checkpoint text" } },
      } }, { status: 201 });
    throw new Error(`unexpected request ${url}`);
  };
  const statement = archiveStatement({ name: "tinkerglass-mod.zip", sha256: digest }, VOUCH_PREDICATE, { mod: "alpha" });
  const bundle = await signStatement(statement, identity, { fetch: fetcher, fulcio: "https://fulcio.test", rekor: "https://rekor.test" });

  const [fulcio, rekor] = requests;
  assert.equal(fulcio.body.credentials.oidcIdentityToken, identity);
  assert.equal(fulcio.body.publicKeyRequest.publicKey.algorithm, "ECDSA");
  const key = createPublicKey(fulcio.body.publicKeyRequest.publicKey.content);
  assert.ok(verify("sha256", Buffer.from("me@example.com"), key, Buffer.from(fulcio.body.publicKeyRequest.proofOfPossession, "base64")),
    "the proof of possession signs the email");

  const envelope = bundle.dsseEnvelope as { payloadType: string; payload: string; signatures: { sig: string }[] };
  const payload = Buffer.from(envelope.payload, "base64");
  assert.deepEqual(JSON.parse(payload.toString()), statement);
  const pae = Buffer.concat([Buffer.from(`DSSEv1 ${envelope.payloadType.length} ${envelope.payloadType} ${payload.length} `), payload]);
  assert.ok(verify("sha256", pae, key, Buffer.from(envelope.signatures[0].sig, "base64")), "the DSSE signature is DER ECDSA over the PAE");

  assert.equal(rekor.body.kind, "dsse");
  assert.equal(JSON.parse(rekor.body.spec.proposedContent.envelope).payload, envelope.payload);
  assert.equal(Buffer.from(rekor.body.spec.proposedContent.verifiers[0], "base64").toString(), CERTIFICATE);

  const material = bundle.verificationMaterial as any;
  assert.equal(material.certificate.rawBytes, "AAECAw==");
  const entry = material.tlogEntries[0];
  assert.equal(entry.logIndex, "42");
  assert.equal(Buffer.from(entry.logId.keyId, "base64").toString("hex"), "ab".repeat(32));
  assert.equal(entry.inclusionPromise.signedEntryTimestamp, "c2V0");
  assert.equal(entry.inclusionProof.checkpoint.envelope, "checkpoint text");
  assert.equal(Buffer.from(entry.inclusionProof.rootHash, "base64").toString("hex"), "cd".repeat(32));
  assert.equal(parseAttestationBundle(bundle, digest), bundle, "the proxy's shape and subject checks accept it");

  // the shape of a bundle GitHub's own signer produced for the same Sigstore services
  const real = JSON.parse(readFileSync(new URL("./fixtures/attestation-set.json", import.meta.url), "utf8")).bundles[0];
  const keys = (value: object) => Object.keys(value).sort();
  const realEntry = real.verificationMaterial.tlogEntries[0];
  assert.equal(bundle.mediaType, real.mediaType);
  assert.deepEqual(keys(entry).filter((key) => key in realEntry), keys(realEntry).filter((key) => key in entry),
    "the same log entry fields");
  assert.deepEqual(keys(entry), keys(realEntry), "no field the real bundle lacks, and none missing");
  assert.deepEqual(keys(entry.inclusionProof), keys(realEntry.inclusionProof));
  assert.deepEqual(keys(entry.inclusionProof.checkpoint), keys(realEntry.inclusionProof.checkpoint));
  assert.deepEqual(entry.kindVersion, realEntry.kindVersion);
  assert.deepEqual(keys(material.certificate), keys(real.verificationMaterial.certificate));
  assert.deepEqual(keys(bundle.dsseEnvelope), keys(real.dsseEnvelope));
  assert.deepEqual(keys(envelope.signatures[0]), keys(real.dsseEnvelope.signatures[0]));
  assert.equal(typeof entry.logIndex, "string");
  assert.equal(typeof entry.inclusionProof.treeSize, "string");
});

test("Fulcio and Rekor failures are reported with their answer", async () => {
  const identity = token({ email: "me@example.com" });
  const answer = (url: string, status: number): typeof fetch => async (input) =>
    String(input).startsWith(url) ? new Response("nope", { status }) : Response.json({ signedCertificateEmbeddedSct: { chain: { certificates: [CERTIFICATE] } } });
  const statement = archiveStatement({ name: "x.zip", sha256: digest }, VOUCH_PREDICATE, {});
  await assert.rejects(signStatement(statement, identity, { fetch: answer("https://fulcio.sigstore.dev", 401) }), /Fulcio answered HTTP 401: nope/);
  await assert.rejects(signStatement(statement, identity, { fetch: answer("https://rekor.sigstore.dev", 500) }), /Rekor answered HTTP 500/);
});
