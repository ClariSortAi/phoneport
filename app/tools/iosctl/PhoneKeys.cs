// What iosctl may type and which keys it may press, in step with the receiver's tables:
// native-ble-prototype/key_strokes.h (characters) and app/src/pc_keys.h (keys).
using System;
using System.Globalization;

static class PhoneKeys {
    // Characters beyond ASCII that the iPhone's U.S. hardware keyboard layout types with
    // Option: the receiver's keys::OptionTable, in its order. A no-break space types a space.
    internal const string OptionCharacters =
        "áéíóúÁÉÍÓÚàèìòùÀÈÌÒÙ"+
        "âêîôûÂÊÎÔÛäëïöüÿÄËÏÖ"+
        "ÜŸãñõÃÑÕçÇåÅøØæÆœŒß¡"+
        "¿€£¥¢©®™°§¶•…–—“”‘’«"+
        "»±≠µπ÷≤≥";
    internal const char NoBreakSpace='\u00A0';
    // The first 48 entries in OptionCharacters are dead-key accented letters (two HID strokes each).
    const int DeadKeyOptionCount=48;
    internal static int StrokeEstimate(string text) {
        if(String.IsNullOrEmpty(text))return 0;
        int strokes=0;
        foreach(char ch in text) {
            int idx=OptionCharacters.IndexOf(ch);
            strokes+=(idx>=0 && idx<DeadKeyOptionCount)?2:1;
        }
        return strokes;
    }
    internal static bool Typable(char ch) {
        return ch=='\t' || ch=='\n' || (ch>=32 && ch<=126) || ch==NoBreakSpace || OptionCharacters.IndexOf(ch)>=0;
    }
    // The receiver's status-line words for a character that stopped text, or null when every
    // character can be typed. Newlines must already be normalized.
    internal static string Refusal(string text) {
        for(int i=0;i<text.Length;i++) {
            char ch=text[i];
            if(Typable(ch))continue;
            string shown;
            UnicodeCategory cat=CharUnicodeInfo.GetUnicodeCategory(ch);
            if(Char.IsHighSurrogate(ch) && i+1<text.Length && Char.IsLowSurrogate(text[i+1]))shown="\""+text.Substring(i,2)+"\"";
            else if(ch<32 || (ch>=127 && ch<160) || Char.IsSurrogate(ch) || ch=='\uFFFD' ||
                    cat==UnicodeCategory.Format || cat==UnicodeCategory.NonSpacingMark)
                shown="U+"+((int)ch).ToString("X4",CultureInfo.InvariantCulture);
            else shown="\""+ch+"\"";
            return "Text not sent: "+shown+" cannot be typed on the iPhone's U.S. keyboard layout.";
        }
        return null;
    }
    internal const int TypeLimit=1024;
    internal static void CheckText(string text,string suffix) {
        if(text.Length==0 || text.Length>TypeLimit)throw new ArgumentException("type accepts 1 to 1,024 characters."+suffix);
        string refusal=Refusal(text);
        if(refusal!=null)throw new ArgumentException(refusal+suffix);
    }

    internal const byte Ctrl=1,Shift=2,Option=4,Command=8;
    // One key press. Vk is set for the keys every receiver maps from a posted key message;
    // anything else goes as Usage and Modifiers in the private message PhonePort 1.0.3 takes.
    internal struct Press { internal ushort Vk; internal byte Usage,Modifiers; }
    internal const string KeyNames="enter, tab, backspace, escape, delete, space, left, right, up, down, pageup, pagedown";
    // NAME, or modifiers and a key joined by +: cmd+a, cmd+shift+z, option+left, shift+tab.
    internal static Press Parse(string name) {
        string[] parts=(name??"").ToLowerInvariant().Split('+');
        byte modifiers=0;
        for(int i=0;i<parts.Length-1;i++) {
            byte bit;
            switch(parts[i]) {
                case "cmd":case "command":bit=Command;break;
                case "shift":bit=Shift;break;
                case "option":case "opt":case "alt":bit=Option;break;
                case "ctrl":case "control":bit=Ctrl;break;
                default:throw new ArgumentException("Unsupported key: "+name+". Modifiers are cmd, shift, option and ctrl.");
            }
            if((modifiers&bit)!=0)throw new ArgumentException("Unsupported key: "+name+" names a modifier twice.");
            modifiers|=bit;
        }
        string key=parts[parts.Length-1];
        ushort vk=0;byte usage;
        switch(key) {
            case "enter":case "return":vk=13;usage=0x28;break;
            case "tab":vk=9;usage=0x2B;break;
            case "back":case "backspace":vk=8;usage=0x2A;break;
            case "left":vk=37;usage=0x50;break;
            case "up":vk=38;usage=0x52;break;
            case "right":vk=39;usage=0x4F;break;
            case "down":vk=40;usage=0x51;break;
            case "space":vk=32;usage=0x2C;break;
            case "escape":case "esc":usage=0x29;break;
            case "delete":case "del":usage=0x4C;break;
            case "pageup":usage=0x4B;break;
            case "pagedown":usage=0x4E;break;
            default:
                if(key.Length==1 && key[0]>='a' && key[0]<='z')usage=(byte)(0x04+key[0]-'a');
                else if(key.Length==1 && key[0]>='1' && key[0]<='9')usage=(byte)(0x1E+key[0]-'1');
                else if(key=="0")usage=0x27;
                else throw new ArgumentException("Unsupported key: "+name+". Keys are "+KeyNames+", or a letter or digit with a modifier.");
                if(modifiers==0)throw new ArgumentException("Unsupported key: "+name+". A letter or digit needs a modifier, for example cmd+"+key+"; use type for text.");
                break;
        }
        return new Press{Vk=modifiers==0?vk:(ushort)0,Usage=usage,Modifiers=modifiers};
    }
}
