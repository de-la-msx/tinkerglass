<script lang="ts">
  import { page } from "$app/state";
  import ModDetail from "#web/components/ModDetail.svelte";
</script>

<ModDetail target={{
  kind: "remote", source: `https://${page.params.host}/${page.params.owner}/${page.params.repo}`,
  tag: page.params.tag, id: page.url.searchParams.get("mod") ?? undefined,
  sha256: page.url.searchParams.get("sha256") ?? undefined,
}} />
