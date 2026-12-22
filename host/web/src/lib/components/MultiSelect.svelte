<script lang="ts" generics="T extends string">
  // A dropdown with a checkbox per option. Nothing checked means no restriction.
  import Icon from "./Icon.svelte";

  let { label, options, selected = $bindable([]), placeholder }: {
    label: string;
    options: { value: T; label: string }[];
    selected?: T[];
    /** shown while nothing is checked */
    placeholder: string;
  } = $props();

  let open = $state(false);
  let root = $state<HTMLElement>();
  const summary = $derived(selected.length === 0 ? placeholder
    : selected.length === 1 ? options.find((option) => option.value === selected[0])?.label ?? selected[0]
    : `${selected.length} selected`);

  function toggle(value: T, checked: boolean) {
    selected = checked ? [...selected, value] : selected.filter((item) => item !== value);
  }
</script>

<svelte:window onpointerdown={(event) => { if (open && root && !root.contains(event.target as Node)) open = false; }}
  onkeydown={(event) => { if (open && event.key === "Escape") open = false; }} />

<div class="multi" bind:this={root}>
  <span class="name" id="multi-{label}">{label}</span>
  <button type="button" class="trigger" aria-haspopup="true" aria-expanded={open} aria-labelledby="multi-{label}"
    onclick={() => { open = !open; }}>
    <span class="value" class:placeholder={selected.length === 0}>{summary}</span>
    <Icon name="chevron" size={14} />
  </button>
  {#if open}
    <div class="panel" role="group" aria-label={label}>
      {#each options as option (option.value)}
        <label class="option">
          <input type="checkbox" checked={selected.includes(option.value)}
            onchange={(event) => toggle(option.value, event.currentTarget.checked)} />
          {option.label}
        </label>
      {/each}
    </div>
  {/if}
</div>

<style>
  .multi { position: relative; display: grid; gap: 5px; min-width: 0; }
  .name { font-size: 13px; font-weight: 620; }
  .trigger { justify-content: space-between; width: 100%; min-width: 0; min-height: 0; padding: 9px 11px; border-radius: 10px;
    border-color: var(--line-strong); background: var(--surface); font: inherit; font-weight: 400; line-height: 21px; }
  .trigger :global(svg) { transform: rotate(90deg); transition: transform 0.15s; }
  .trigger[aria-expanded="true"] :global(svg) { transform: rotate(-90deg); }
  @media (min-width: 701px) { .trigger { box-sizing: border-box; height: 41px; } }
  @media (max-width: 700px) { .trigger { min-height: 44px; font-size: 16px; } }
  .value { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .value.placeholder { color: var(--muted); }
  .panel { position: absolute; top: 100%; left: 0; z-index: 20; display: grid; gap: 1px; min-width: 100%; margin-top: 4px; padding: 4px;
    border: 1px solid var(--line-strong); border-radius: 10px; background: var(--surface); box-shadow: var(--shadow); }
  .option { display: flex; align-items: center; gap: 8px; padding: 5px 8px; border-radius: 6px; font-size: 14px; font-weight: 500; white-space: nowrap; cursor: pointer; }
  .option:hover { background: var(--accent-soft); }
  .option input { width: 15px; height: 15px; margin: 0; accent-color: var(--accent); }
</style>
