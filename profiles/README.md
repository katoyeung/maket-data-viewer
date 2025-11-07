# Market Data Viewer Profiles

This directory contains configuration profiles for the market data viewer.

## Quick Start

```bash
# Use a profile
./build/mkt-viewer --profile production
./build/mkt-viewer --profile development
./build/mkt-viewer --profile binance
```

## Directory Structure

- `environments/` - Complete configurations for different environments
  - `production.json` - Full production setup with all exchanges
  - `development.json` - Minimal setup for development

- `exchanges/` - Exchange-specific base configurations
  - `binance.json` - Binance exchange configuration
  - `okx.json` - OKX exchange configuration
  - `bitget.json` - Bitget exchange configuration
  - `hashkey.json` - HashKey exchange configuration

- `templates/` - Example templates for creating custom profiles
  - `single_exchange.json` - Template for single exchange setup

## Profile Format

```json
{
  "profile_name": "my_profile",
  "description": "Optional description",
  "exchanges": [
    {
      "name": "binance",
      "websocket_url": "",
      "symbols": ["BTCUSDT", "ETHUSDT"]
    }
  ],
  "update_interval_ms": 500,
  "disruptor_buffer_size": 1024,
  "enable_latency_metrics": true
}
```

## Profile Resolution

The viewer searches for profiles in this order:
1. Direct path (if `/` or `\` in profile name)
2. `profiles/` directory (backward compatibility)
3. `profiles/environments/` directory
4. `profiles/exchanges/` directory
5. `profiles/templates/` directory

## Creating Custom Profiles

1. Copy a template from `templates/` directory
2. Modify the configuration as needed
3. Save in `environments/` or root `profiles/` directory
4. Use with `--profile your_profile_name`

## Best Practices

- Use environment profiles for complete setups
- Use exchange configs for reusable exchange settings
- Document your profile purpose in comments
- Test profiles before committing
