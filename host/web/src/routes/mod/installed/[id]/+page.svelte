<script lang="ts">
  import { page } from "$app/state";
  import ModDetail from "#web/components/ModDetail.svelte";
</script>

<ModDetail target={{ kind: "installed", id: page.params.id ?? "" }} />
