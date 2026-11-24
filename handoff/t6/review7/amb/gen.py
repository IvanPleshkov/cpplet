import itertools, os
T=["bool","char","signed char","unsigned char","short","unsigned short","int","unsigned","long","unsigned long","long long","unsigned long long","float","double","wchar_t","char8_t","char16_t","char32_t"]
args={"bool":"true","char":"'a'","signed char":None,"unsigned char":None,"short":None,"unsigned short":None,"int":"1","unsigned":"1u","long":"1L","unsigned long":"1UL","long long":"1LL","unsigned long long":"1ULL","float":"1.0f","double":"1.0","wchar_t":"L'a'","char8_t":"u8'a'","char16_t":"u'a'","char32_t":"U'a'"}
n=0
# pairs and some triples of candidates, arg from variable (and literal where exists)
cands=[ "int","unsigned","long","unsigned char","unsigned short","short","signed char","char","double","float","bool","long long","unsigned long","char32_t","wchar_t"]
sets=[]
for a,b in itertools.combinations(cands,2): sets.append((a,b))
for tri in [("int","unsigned char","double"),("int","long","double"),("unsigned","long","float"),("int","unsigned","bool"),("short","unsigned short","char"),("int","float","bool"),("long","long long","double"),("char","signed char","unsigned char"),("int","unsigned","long","unsigned long")]: sets.append(tri)
for s in sets:
  for at in T:
    for form in ("var","lit"):
      if form=="lit" and not args[at]: continue
      n+=1
      body=[]
      for i,p in enumerate(s): body.append(f"int f({p}) {{ return {i+10}; }}")
      if form=="var": call=f"  {at} x = 1;\n  return f(x);"
      else: call=f"  return f({args[at]});"
      src="\n".join(body)+"\nint main() {\n"+call+"\n}\n"
      open(f"c{n:04d}.cpp","w").write(f"// set={s} arg={at} {form}\n"+src)
print(n)
