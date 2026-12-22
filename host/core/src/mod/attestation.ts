export interface SigstoreBundle {
  mediaType: string;
  verificationMaterial: Record<string, unknown>;
  dsseEnvelope: {
    payloadType: string;
    payload: string;
    signatures: unknown[];
  };
}

const object = (value: unknown): value is Record<string, unknown> =>
  !!value && typeof value === "object" && !Array.isArray(value);

function isBundle(value: unknown): value is SigstoreBundle {
  if (!object(value) || typeof value.mediaType !== "string" ||
      !/^application\/vnd\.dev\.sigstore\.bundle(?:\.v0\.\d+\+json|\+json;version=\d+(?:\.\d+)*)$/.test(value.mediaType) ||
      !object(value.verificationMaterial) || !object(value.dsseEnvelope)) return false;
  const envelope = value.dsseEnvelope;
  return typeof envelope.payloadType === "string" && typeof envelope.payload === "string" &&
    Array.isArray(envelope.signatures) && envelope.signatures.length > 0;
}

function statement(value: SigstoreBundle): unknown {
  let statement: unknown;
  try {
    const bytes = Uint8Array.from(atob(value.dsseEnvelope.payload.replace(/-/g, "+").replace(/_/g, "/")), (c) => c.charCodeAt(0));
    statement = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(bytes));
  } catch { throw new Error("invalid attestation statement"); }
  return statement;
}

/** Structural and subject checks only; these do not authenticate the signed claims. */
export function parseAttestationBundle(value: unknown, digest: string): SigstoreBundle {
  if (!isBundle(value)) throw new Error("invalid Sigstore bundle");
  const body = statement(value);
  if (!object(body) || !Array.isArray(body.subject) || !body.subject.some((subject) =>
        object(subject) && object(subject.digest) && subject.digest.sha256 === digest))
    throw new Error("attestation subject does not match the archive");
  return value;
}
