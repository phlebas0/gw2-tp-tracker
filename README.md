# gw2-tp-tracker

A Guild Wars 2 addon for [Nexus](https://raidcore.gg/gw2/nexus) that tracks Trading Post transactions, realised profits, open orders, and trading history. This addon is inspired by [Flipping Utilities](https://github.com/Flipping-Utilities/flipping-utilities) for Old School RuneScape. This project aims to bring comparable functionality to Guild Wars 2.

## How it works

The addon retrieves current and completed Trading Post transactions from the [Guild Wars 2 API](https://wiki.guildwars2.com/wiki/API:2/commerce/transactions) every five minutes and stores them in a local SQLite database.

Profits are calculated using first-in, first-out (FIFO) matching, accounting for Trading Post fees and estimated cancellation losses. Individual transactions can be manually excluded to prevent personal purchases or unrelated sales from affecting profit calculations.

## Tech stack

| Technology | Purpose |
| --- | --- |
| C++17 | Core application |
| [Nexus API](https://github.com/RaidcoreGG/Nexus-API) | In-game integration |
| [Dear ImGui](https://github.com/ocornut/imgui) | User interface |
| [GW2 API](https://wiki.guildwars2.com/wiki/API:Main) | Transaction data |
| [SQLite](https://sqlite.org/) | Local historical storage |
| [nlohmann/json](https://github.com/nlohmann/json) | JSON parsing |
| [WinHTTP](https://learn.microsoft.com/en-us/windows/win32/winhttp/winhttp-start-page) | API requests |
| [CMake](https://cmake.org/) | Build configuration |

## Installation

1. Install [Nexus](https://raidcore.gg/gw2/nexus).
2. Download `TPTracker.dll` from this repository and place it in your GW2 `addons` directory.
3. Load TP Tracker through Nexus.
4. Generate an [API key](https://account.arena.net/applications) with `account` and `tradingpost` permissions.
5. Enter the key in the addon settings.

The default keybind is `Alt + Shift + T`.

## Data storage

Trading history is stored locally in `trades.db` within the addon's data directory.
Data can be exported to CSV. Transactions completed while offline are retrieved upon reconnecting, subject to the API's historical data limit.

## Limitations

- The GW2 API caches Trading Post data for five minutes, so tracking cannot be instantaneous.
- Losses from cancelled listings (ergo 'lost' listing fees) are estimated because cancellations are not directly exposed by the API.
  - The extent to which this affects you depends on how you trade. I personally focus on high-volume, low-margin items and generally avoid items undergoing sudden price volatility. As a result, I very rarely need to relist an item. However, this limitation is likely to be more significant for those trading slower-moving, higher-value items, which may require more frequent relisting.
  - The ideal, albeit inconvenient, approach is to force a refresh after cancelling a listing and before relisting the item. Given that the GW2 API caches Trading Post data for five minutes, a forced refresh may not immediately reflect the cancellation. You should therefore ensure that the cancellation has been registered by the app before relisting the item, allowing the associated lost listing fees to be accounted for.
