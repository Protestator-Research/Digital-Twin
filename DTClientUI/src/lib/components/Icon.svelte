<script module lang="ts">
  export type IconName =
    | "chevron"
    | "refresh"
    | "settings"
    | "plug"
    | "unplug"
    | "close"
    | "warning"
    | "alert"
    | "info"
    | "chart"
    | "table"
    | "function"
    | "group"
    | "variable"
    | "project"
    | "twin"
    | "folder"
    | "download"
    | "sun"
    | "moon"
    | "spinner";
</script>

<script lang="ts">
  let { name, size = 14 }: { name: IconName; size?: number } = $props();
</script>

<svg
  class:spin={name === "spinner"}
  width={size}
  height={size}
  viewBox="0 0 16 16"
  fill="none"
  stroke="currentColor"
  stroke-width="1.5"
  stroke-linecap="round"
  stroke-linejoin="round"
  aria-hidden="true"
  focusable="false"
>
  {#if name === "chevron"}
    <path d="M6 3.5 10.5 8 6 12.5" />
  {:else if name === "refresh"}
    <path d="M13 8a5 5 0 1 1-1.6-3.7" />
    <path d="M13 2.5v3h-3" />
  {:else if name === "settings"}
    <path d="M2.5 4.5h7M12.5 4.5h1M2.5 11.5h1M6.5 11.5h7" />
    <circle cx="11" cy="4.5" r="1.5" />
    <circle cx="5" cy="11.5" r="1.5" />
  {:else if name === "plug"}
    <path d="M5.5 2v3M10.5 2v3M4 5h8v2.5a4 4 0 0 1-8 0V5ZM8 11.5V14" />
  {:else if name === "unplug"}
    <path d="M5.5 2v3M10.5 2v3M4 5h8v2.5a4 4 0 0 1-8 0V5Z" />
    <path d="M2 14 14 2" />
  {:else if name === "close"}
    <path d="m4 4 8 8M12 4l-8 8" />
  {:else if name === "warning"}
    <path d="M8 2.5 14 13H2L8 2.5Z" />
    <path d="M8 6.5v3M8 11.3v.2" />
  {:else if name === "alert"}
    <circle cx="8" cy="8" r="6" />
    <path d="M8 4.8V8.5M8 10.8v.2" />
  {:else if name === "info"}
    <circle cx="8" cy="8" r="6" />
    <path d="M8 7.3v3.7M8 5v.2" />
  {:else if name === "chart"}
    <path d="M2 2.5v11h12" />
    <path d="m4.5 10 2.5-3.5 2 2 3.5-4.5" />
  {:else if name === "table"}
    <rect x="2" y="3" width="12" height="10" rx="1" />
    <path d="M2 6.5h12M2 10h12M6.5 3v10" />
  {:else if name === "function"}
    <path d="M9.5 2.5c-1.7 0-2.2 1-2.5 2.5l-.8 6c-.3 1.500-.8 2.500-2.700 2.500M4.200 7h5" />
  {:else if name === "group"}
    <path d="M2 4.5a1 1 0 0 1 1-1h3l1.500 1.500H13a1 1 0 0 1 1 1V12a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V4.500Z" />
  {:else if name === "variable"}
    <circle cx="8" cy="8" r="2.5" />
  {:else if name === "project"}
    <path d="M2.500 4.500 8 2l5.500 2.500L8 7 2.500 4.500ZM2.500 8 8 10.500 13.500 8M2.500 11.500 8 14l5.500-2.500" />
  {:else if name === "twin"}
    <rect x="2.500" y="2.500" width="7" height="7" rx="1" />
    <rect x="6.500" y="6.500" width="7" height="7" rx="1" />
  {:else if name === "folder"}
    <path d="M2 4.500a1 1 0 0 1 1-1h3l1.500 1.500H13a1 1 0 0 1 1 1V12a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V4.500Z" />
  {:else if name === "download"}
    <path d="M8 2.500v7.500M4.800 7 8 10.200 11.200 7M2.500 13h11" />
  {:else if name === "sun"}
    <circle cx="8" cy="8" r="2.8" />
    <path d="M8 1.5v1.500M8 13v1.500M1.500 8h1.500M13 8h1.500M3.400 3.400l1.100 1.100M11.500 11.500l1.100 1.100M12.600 3.400l-1.100 1.100M4.500 11.500l-1.100 1.100" />
  {:else if name === "moon"}
    <path d="M13.500 9.500A5.500 5.500 0 0 1 6.500 2.500a5.500 5.500 0 1 0 7 7Z" />
  {:else if name === "spinner"}
    <path d="M8 2a6 6 0 1 0 6 6" />
  {/if}
</svg>

<style>
  .spin {
    animation: spin 0.9s linear infinite;
  }
  @keyframes spin {
    to {
      transform: rotate(360deg);
    }
  }
  @media (prefers-reduced-motion: reduce) {
    .spin {
      animation-duration: 3s;
    }
  }
</style>
