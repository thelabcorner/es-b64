// Pure preflight; never opens a host or loads a native library.
export function selectLiveModes(args,{vendorExists,accelExists,localQualified}){
  if(args.length!==0&&(args.length!==2||args[0]!=='--mode'||!['es3','native','both'].includes(args[1])))
    throw Error('Expected --mode es3|native|both');
  const mode=args[1]||'both';
  const modes=mode==='both'?['es3','native']:[mode];
  if(modes.includes('es3')&&!vendorExists)throw Error('ESB64: missing portable vendor; build first');
  if(modes.includes('native')&&(!accelExists||!localQualified))throw Error('ESB64: native lane requires a current local-native composition receipt');
  return modes;
}