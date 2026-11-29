# OOPs

struct Vec3 x y z

p = Vec3 10 1 (z = 20)

;; Types are always capitalized, so we don't need any special syntax.
generic tostring self Self { String }

generic + self Self other Self { Self }
generic - self Self other Self { Self }
generic * self Self other Self { Self }
generic / self Self other Self { Self }

class Algebraic + - * /
class Stringable tostring

generic name self Self { String }
generic is-character Self Self { Bool }

class Character name is-character

method name self Vec3 { "Vec3!" }
method is-character self Vec3 { true }

method + self Vec3 other Vec3 { Vec3 
	Vec3 (x = (+ self.x other.x)) \
		(y = (+ self.y other.y)) \
		(z = (+ self.z other.z))
}

method - self Vec3 other Vec3 { Vec3 
	Vec3 (x = (- self.x other.x)) \
		(y = (- self.y other.y)) \
		(z = (- self.z other.z))
}

method * self Vec3 other Vec3 { Vec3 
	Vec3 (x = (* self.x other.x)) \
		(y = (* self.y other.y)) \
		(z = (* self.z other.z))
}

method / self Vec3 other Vec3 { Vec3 
	Vec3 (x = (/ self.x other.x)) \
		(y = (/ self.y other.y)) \
		(z = (/ self.z other.z))
}

assert (is Vec3 Algebraic) ; True
assert (is Vec3 (& Algebraic Character))

generic display self Self { Nothing }
method display self (& Algebraic Character) {
	echo "Algebraic Character"
}

a := Vec3 10 20 30
b := Vec3 30 20 10

display a

assert (= (+ a b) (Vec3 40 40 40))

x List.[String] := [
	"Hello"
]

x Record.[String String] := record [
	y = "hello"
]
