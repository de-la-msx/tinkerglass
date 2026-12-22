export type JsonToken = { text: string; kind: "key" | "string" | "number" | "literal" | "" };

export function highlightJson(value: unknown): JsonToken[] {
  const json = JSON.stringify(value, null, 2);
  if (json === undefined) throw new Error("Cannot display non-JSON data");
  const pattern = /"(?:\\.|[^"\\])*"(?=\s*:)|"(?:\\.|[^"\\])*"|-?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?|\b(?:true|false|null)\b/g;
  const tokens: JsonToken[] = [];
  let end = 0;
  for (const match of json.matchAll(pattern)) {
    if (match.index > end) tokens.push({ text: json.slice(end, match.index), kind: "" });
    const text = match[0];
    const next = match.index + text.length;
    const kind = text[0] === '"' ? (/^\s*:/.test(json.slice(next)) ? "key" : "string")
      : /^(?:true|false|null)$/.test(text) ? "literal" : "number";
    tokens.push({ text, kind });
    end = next;
  }
  if (end < json.length) tokens.push({ text: json.slice(end), kind: "" });
  return tokens;
}
