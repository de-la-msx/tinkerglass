<script lang="ts">
  import Icon from "./Icon.svelte";
</script>

<div class="note warn" data-testid="experimental-warning">
  <Icon name="alert" />
  <strong>Experimental software.</strong>
  <span>
    tinkerglass is early and not made or supported by DJI. It has been tested with firmware 01.00.1600
    only. Installing it can have unexpected effects on your goggles, and you use it at your own risk. Repeated crashes
    or an unhealthy start fall back to the stock menu, and stock system files are never changed.
  </span>
</div>
