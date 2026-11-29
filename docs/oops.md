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

a := Vec3 10 20 30
b := Vec3 30 20 10

assert (= (+ a b) (Vec3 40 40 40))
