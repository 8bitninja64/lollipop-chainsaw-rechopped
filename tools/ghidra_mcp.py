"""Call the local Ghidra MCP bridge; run with a Python environment containing mcp.

Requests are a JSON array of {tool, arguments}. Outputs may contain game-derived
code: keep them under ignored build/. No network upload is performed by this client.
"""
import argparse
import asyncio
import json
import os
from pathlib import Path
from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

async def run(args):
    params = StdioServerParameters(command=str(args.bridge), args=['--transport', 'stdio'],
        env=dict(os.environ, GHIDRA_MCP_URL='http://127.0.0.1:8089'))
    async with stdio_client(params) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            catalog = await session.list_tools()
            args.output.mkdir(parents=True, exist_ok=True)
            (args.output / 'catalog.json').write_text(catalog.model_dump_json(indent=2), encoding='utf-8')
            available = {tool.name for tool in catalog.tools}
            for i, request in enumerate(json.loads(args.requests.read_text(encoding='utf-8'))):
                tool = request['tool']
                if tool not in available:
                    raise ValueError(f'Tool not advertised: {tool}; inspect catalog.json')
                result = await session.call_tool(tool, request.get('arguments', {}))
                (args.output / f'{i:02d}-{tool}.json').write_text(result.model_dump_json(indent=2), encoding='utf-8')
                print(f'{tool}: isError={result.isError}')
                if result.isError:
                    raise RuntimeError(f'{tool} failed; inspect saved response')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bridge', type=Path, required=True)
    parser.add_argument('--requests', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    asyncio.run(run(parser.parse_args()))
