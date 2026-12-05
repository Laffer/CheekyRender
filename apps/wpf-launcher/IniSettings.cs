using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

namespace CheekyRender.WpfLauncher {
    internal sealed class IniSettings {
        internal readonly string FileName;
        internal IniSettings() {
            var local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            FileName=Path.Combine(local, "CheekyRender", "settings.ini");
        }
        internal Dictionary<string,string> Read() {
            var result=new Dictionary<string,string>(StringComparer.OrdinalIgnoreCase);
            if (!File.Exists(FileName)) return result;
            bool active=false;
            foreach (var line in File.ReadAllLines(FileName,Encoding.Default)) {
                var value=line.Trim();
                if (value.StartsWith("#") || value.StartsWith(";") || value.Length==0) continue;
                if (value.StartsWith("[") && value.EndsWith("]")) { active=value=="[Settings]"; continue; }
                if (!active) continue;
                var split=value.IndexOf('=');
                if(split>0) result[value.Substring(0,split).Trim()]=value.Substring(split+1).Trim();
            }
            return result;
        }
    }
}
